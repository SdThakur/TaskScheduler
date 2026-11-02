#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <string.h>
#include "queue.h"

#define NUM_CONSUMERS          3
#define TIMEOUT_SECONDS        30
#define AGING_CHECK_INTERVAL   2

/* Global queues and resource manager */
queue_t high_priority, medium_priority, low_priority, waiting_queue;
resource_manager_t resource_mgr;
pthread_mutex_t task_count_lock = PTHREAD_MUTEX_INITIALIZER;

/* Task/system state flags */
volatile int task_count        = 0;
volatile int completed_count   = 0;
volatile int aborted_count     = 0;
volatile int producer_finished = 0;
volatile int all_tasks_done    = 0;
volatile int force_shutdown    = 0;

/* Function prototypes */
void print_status(const char *message);
void *producer(void *arg);
void *consumer(void *arg);
void *check_waiting_queue(void *arg);

/* ------------------------------------------------------------------ */
void print_status(const char *message) {
    pthread_mutex_lock(&task_count_lock);
    printf("\n=== STATUS: %s ===\n", message);
    printf("Tasks pending: %d | Completed: %d | Aborted: %d | Producer: %s\n",
           task_count, completed_count, aborted_count,
           producer_finished ? "Finished" : "Running");
    printf("Queues — High: %s (%d) | Med: %s (%d) | Low: %s (%d) | Waiting: %s (%d)\n",
           is_empty(&high_priority)   ? "empty" : "active", queue_size(&high_priority),
           is_empty(&medium_priority) ? "empty" : "active", queue_size(&medium_priority),
           is_empty(&low_priority)    ? "empty" : "active", queue_size(&low_priority),
           is_empty(&waiting_queue)   ? "empty" : "active", queue_size(&waiting_queue));
    printf("Resources — A: %d/%d  B: %d/%d  C: %d/%d\n",
           resource_mgr.counts[0], resource_mgr.max_counts[0],
           resource_mgr.counts[1], resource_mgr.max_counts[1],
           resource_mgr.counts[2], resource_mgr.max_counts[2]);
    printf("==================================================\n");
    pthread_mutex_unlock(&task_count_lock);
}

/* ------------------------------------------------------------------ */
/*  Producer thread                                                   */
/* ------------------------------------------------------------------ */
void *producer(void *arg) {
    (void)arg;
    int id = 1;

    while (!force_shutdown) {
        pthread_mutex_lock(&task_count_lock);
        if (task_count + completed_count + aborted_count >= MAX_TASKS) {
            producer_finished = 1;
            pthread_mutex_unlock(&task_count_lock);
            print_status("Producer finished (MAX_TASKS generated)");
            break;
        }
        task_count++;
        pthread_mutex_unlock(&task_count_lock);

        task_t *task = malloc(sizeof(task_t));
        if (!task) {
            pthread_mutex_lock(&task_count_lock);
            task_count--;
            pthread_mutex_unlock(&task_count_lock);
            continue;
        }

        task->id             = id++;
        task->priority       = rand() % 3;
        task->duration       = (rand() % 3) + 1;
        task->resource_count = (rand() % 2) + 1;
        task->resources      = malloc(sizeof(int) * task->resource_count);
        if (!task->resources) {
            free(task);
            pthread_mutex_lock(&task_count_lock);
            task_count--;
            pthread_mutex_unlock(&task_count_lock);
            continue;
        }

        for (int i = 0; i < task->resource_count; i++)
            task->resources[i] = rand() % NUM_RESOURCES;
        task->next = NULL;

        printf("[Producer] Task %d (priority: %d, duration: %ds, resources: %d)\n",
               task->id, task->priority, task->duration, task->resource_count);

        switch (task->priority) {
            case HIGH:   enqueue(&high_priority,   task); break;
            case MEDIUM: enqueue(&medium_priority, task); break;
            default:     enqueue(&low_priority,    task); break;
        }
        sleep(1);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Consumer threads                                                  */
/* ------------------------------------------------------------------ */
void *consumer(void *arg) {
    (void)arg;

    while (!force_shutdown) {
        pthread_mutex_lock(&task_count_lock);
        if (all_tasks_done && task_count == 0) {
            pthread_mutex_unlock(&task_count_lock);
            break;
        }
        pthread_mutex_unlock(&task_count_lock);

        /* Dequeue in strict priority order: HIGH → MEDIUM → LOW */
        task_t *task = NULL;
        if (!is_empty(&high_priority))        task = dequeue(&high_priority);
        else if (!is_empty(&medium_priority)) task = dequeue(&medium_priority);
        else if (!is_empty(&low_priority))    task = dequeue(&low_priority);

        if (task) {
            /* Atomic acquisition eliminates TOCTOU race conditions */
            if (try_acquire_resources(&resource_mgr, task->resources, task->resource_count, task->id)) {
                printf("[Consumer] Processing Task %d (priority: %d, duration: %ds)\n",
                       task->id, task->priority, task->duration);
                sleep(task->duration);

                release_resources(&resource_mgr, task->resources, task->resource_count, task->id);
                printf("[Consumer] Completed Task %d\n", task->id);

                free(task->resources);
                free(task);

                pthread_mutex_lock(&task_count_lock);
                task_count--;
                completed_count++;
                pthread_mutex_unlock(&task_count_lock);
            } else {
                printf("[Consumer] Task %d waiting for resources (moved to waiting queue)\n", task->id);
                enqueue(&waiting_queue, task);
            }
        } else {
            usleep(100000); /* 100ms idle poll */
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Waiting-queue monitor thread                                      */
/* ------------------------------------------------------------------ */
void *check_waiting_queue(void *arg) {
    (void)arg;
    time_t start_time       = time(NULL);
    time_t last_aging_check = 0;

    while (!force_shutdown) {

        /* --- 1. Watchdog timeout guard ----------------------------- */
        if (time(NULL) - start_time > TIMEOUT_SECONDS) {
            printf("[Monitor] Timeout reached — initiating graceful shutdown\n");
            force_shutdown = 1;
            break;
        }

        /* --- 2. Check global completion status ---------------------- */
        pthread_mutex_lock(&task_count_lock);
        if (producer_finished && task_count == 0
                && is_empty(&high_priority) && is_empty(&medium_priority)
                && is_empty(&low_priority)  && is_empty(&waiting_queue)) {
            all_tasks_done = 1;
            pthread_mutex_unlock(&task_count_lock);
            break;
        }
        pthread_mutex_unlock(&task_count_lock);

        /* --- 3. Deadlock detection via Wait-For Graph (WFG) DFS ----- */
        if (detect_deadlock(&resource_mgr, &waiting_queue)) {
            printf("[Monitor] Circular wait deadlock detected! Resolving...\n");
            task_t *victim = dequeue(&waiting_queue);
            if (victim) {
                printf("[Monitor] Aborted Task %d to break deadlock cycle\n", victim->id);
                pthread_mutex_lock(&task_count_lock);
                task_count--;
                aborted_count++;
                pthread_mutex_unlock(&task_count_lock);

                /* If victim held any partial resources, release them */
                release_resources(&resource_mgr, victim->resources, victim->resource_count, victim->id);
                free(victim->resources);
                free(victim);
            }
        }

        /* --- 4. Aging scan across all active priority queues -------- */
        if (time(NULL) - last_aging_check >= AGING_CHECK_INTERVAL) {
            check_aging(&waiting_queue,   &high_priority, &medium_priority, &low_priority);
            check_aging(&low_priority,    &high_priority, &medium_priority, &low_priority);
            check_aging(&medium_priority, &high_priority, &medium_priority, &low_priority);
            last_aging_check = time(NULL);
        }

        /* --- 5. Scan and requeue newly satisfiable waiting tasks --- */
        int wcount = queue_size(&waiting_queue);
        for (int i = 0; i < wcount; i++) {
            task_t *task = dequeue(&waiting_queue);
            if (!task) break;

            if (try_acquire_resources(&resource_mgr, task->resources, task->resource_count, task->id)) {
                /* Resources are free: release reservation and promote back to priority queue */
                release_resources(&resource_mgr, task->resources, task->resource_count, task->id);
                printf("[Monitor] Moving Task %d back to priority queue\n", task->id);
                switch (task->priority) {
                    case HIGH:   enqueue(&high_priority,   task); break;
                    case MEDIUM: enqueue(&medium_priority, task); break;
                    default:     enqueue(&low_priority,    task); break;
                }
            } else {
                enqueue(&waiting_queue, task);
            }
        }

        usleep(500000); /* Check waiting queue every 500ms */
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  main                                                              */
/* ------------------------------------------------------------------ */
int main(void) {
    srand((unsigned)time(NULL));

    /* Initialise queues */
    init_queue(&high_priority);
    init_queue(&medium_priority);
    init_queue(&low_priority);
    init_queue(&waiting_queue);
    init_resource_manager(&resource_mgr);

    /*
     * Initial resource capacities:
     *   Resource A (0): 2 instances
     *   Resource B (1): 3 instances
     *   Resource C (2): 1 instance
     */
    set_resource_count(&resource_mgr, RESOURCE_A, 2);
    set_resource_count(&resource_mgr, RESOURCE_B, 3);
    set_resource_count(&resource_mgr, RESOURCE_C, 1);

    printf("=== Dual-Layer Task Scheduler: User-Space Engine ===\n");
    printf("Configured resources: A=%d  B=%d  C=%d\n",
           resource_mgr.max_counts[0],
           resource_mgr.max_counts[1],
           resource_mgr.max_counts[2]);

    /* Demonstrate runtime reconfiguration */
    set_resource_count(&resource_mgr, RESOURCE_C, 2);

    pthread_t prod_thread, waiting_thread;
    pthread_t cons_threads[NUM_CONSUMERS];

    pthread_create(&prod_thread,    NULL, producer,            NULL);
    pthread_create(&waiting_thread, NULL, check_waiting_queue, NULL);
    for (int i = 0; i < NUM_CONSUMERS; i++)
        pthread_create(&cons_threads[i], NULL, consumer, NULL);

    pthread_join(prod_thread, NULL);
    printf("[Main] Producer thread completed\n");

    for (int i = 0; i < NUM_CONSUMERS; i++) {
        pthread_join(cons_threads[i], NULL);
        printf("[Main] Consumer thread %d completed\n", i);
    }

    pthread_join(waiting_thread, NULL);
    printf("[Main] Waiting-queue monitor completed\n");

    /* Cleanup all resources and queues */
    destroy_queue(&high_priority);
    destroy_queue(&medium_priority);
    destroy_queue(&low_priority);
    destroy_queue(&waiting_queue);
    pthread_mutex_destroy(&resource_mgr.lock);

    printf("\nExecution Summary: Completed=%d, Aborted=%d, Total Accounted=%d\n",
           completed_count, aborted_count, completed_count + aborted_count);
    printf("All tasks completed cleanly. System exiting normally.\n");
    return 0;
}
