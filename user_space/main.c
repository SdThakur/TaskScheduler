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
volatile int task_count      = 0;
volatile int producer_finished = 0;
volatile int all_tasks_done  = 0;
volatile int force_shutdown  = 0;

/* Function prototypes */
void print_status(const char *message);
int  can_acquire_resources(int *resources, int count);
void acquire_resources(int *resources, int count, int task_id);
void release_resources(int *resources, int count, int task_id);
void *producer(void *arg);
void *consumer(void *arg);
void *check_waiting_queue(void *arg);

/* ------------------------------------------------------------------ */
void print_status(const char *message) {
    pthread_mutex_lock(&task_count_lock);
    printf("\n=== STATUS: %s ===\n", message);
    printf("Tasks pending: %d (Producer: %s)\n", task_count,
           producer_finished ? "Finished" : "Running");
    printf("Queues — High: %s  Medium: %s  Low: %s  Waiting: %s\n",
           is_empty(&high_priority)   ? "empty" : "has tasks",
           is_empty(&medium_priority) ? "empty" : "has tasks",
           is_empty(&low_priority)    ? "empty" : "has tasks",
           is_empty(&waiting_queue)   ? "empty" : "has tasks");
    printf("Resources — A: %d/%d  B: %d/%d  C: %d/%d\n",
           resource_mgr.counts[0], resource_mgr.max_counts[0],
           resource_mgr.counts[1], resource_mgr.max_counts[1],
           resource_mgr.counts[2], resource_mgr.max_counts[2]);
    printf("================================\n");
    pthread_mutex_unlock(&task_count_lock);
}

/* ------------------------------------------------------------------ */
/*  Resource helpers                                                    */
/* ------------------------------------------------------------------ */

/*
 * can_acquire_resources — check whether all requested resources are
 * currently available (without actually acquiring them).
 */
int can_acquire_resources(int *resources, int count) {
    pthread_mutex_lock(&resource_mgr.lock);
    for (int i = 0; i < count; i++) {
        int res = resources[i];
        if (res < 0 || res >= NUM_RESOURCES || resource_mgr.counts[res] <= 0) {
            pthread_mutex_unlock(&resource_mgr.lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&resource_mgr.lock);
    return 1;
}

/*
 * acquire_resources — decrement available counts and record allocation.
 *
 * FIX (deadlock detection): uses task_id % MAX_TASKS as the index into
 * the allocated[][] matrix so that detect_deadlock() can build accurate
 * wait-for graph edges.  Previously the global task_count was used, which
 * was incorrect (task_count changes while tasks run).
 */
void acquire_resources(int *resources, int count, int task_id) {
    pthread_mutex_lock(&resource_mgr.lock);
    for (int i = 0; i < count; i++) {
        int res = resources[i];
        if (res >= 0 && res < NUM_RESOURCES) {
            resource_mgr.counts[res]--;
            resource_mgr.allocated[res][task_id % MAX_TASKS] = 1;
        }
    }
    pthread_mutex_unlock(&resource_mgr.lock);
}

/*
 * release_resources — increment available counts and clear allocation.
 */
void release_resources(int *resources, int count, int task_id) {
    pthread_mutex_lock(&resource_mgr.lock);
    for (int i = 0; i < count; i++) {
        int res = resources[i];
        if (res >= 0 && res < NUM_RESOURCES) {
            resource_mgr.counts[res]++;
            /* Clamp: never exceed the configured maximum */
            if (resource_mgr.counts[res] > resource_mgr.max_counts[res])
                resource_mgr.counts[res] = resource_mgr.max_counts[res];
            resource_mgr.allocated[res][task_id % MAX_TASKS] = 0;
        }
    }
    pthread_mutex_unlock(&resource_mgr.lock);
}

/* ------------------------------------------------------------------ */
/*  Producer thread                                                     */
/* ------------------------------------------------------------------ */
void *producer(void *arg) {
    (void)arg;
    int id = 1;

    while (!force_shutdown) {
        pthread_mutex_lock(&task_count_lock);
        if (task_count >= MAX_TASKS) {
            producer_finished = 1;
            pthread_mutex_unlock(&task_count_lock);
            print_status("Producer finished (MAX_TASKS reached)");
            break;
        }
        task_count++;
        pthread_mutex_unlock(&task_count_lock);

        task_t *task = malloc(sizeof(task_t));
        if (!task) continue;

        task->id             = id++;
        task->priority       = rand() % 3;
        task->duration       = (rand() % 3) + 1;
        task->resource_count = rand() % 2 + 1;
        task->resources      = malloc(sizeof(int) * task->resource_count);
        if (!task->resources) { free(task); continue; }

        for (int i = 0; i < task->resource_count; i++)
            task->resources[i] = rand() % NUM_RESOURCES;
        task->next = NULL;

        printf("[Producer] Task %d  priority=%d  resources=%d\n",
               task->id, task->priority, task->resource_count);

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
/*  Consumer threads                                                    */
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

        /* Pick highest-priority available task */
        task_t *task = NULL;
        if (!is_empty(&high_priority))        task = dequeue(&high_priority);
        else if (!is_empty(&medium_priority)) task = dequeue(&medium_priority);
        else if (!is_empty(&low_priority))    task = dequeue(&low_priority);

        if (task) {
            if (can_acquire_resources(task->resources, task->resource_count)) {
                acquire_resources(task->resources, task->resource_count, task->id);

                printf("[Consumer] Processing Task %d  priority=%d  duration=%ds\n",
                       task->id, task->priority, task->duration);
                sleep(task->duration);

                release_resources(task->resources, task->resource_count, task->id);
                printf("[Consumer] Completed Task %d\n", task->id);

                free(task->resources);
                free(task);

                pthread_mutex_lock(&task_count_lock);
                task_count--;
                pthread_mutex_unlock(&task_count_lock);
            } else {
                printf("[Consumer] Task %d waiting for resources\n", task->id);
                enqueue(&waiting_queue, task);
            }
        } else {
            sleep(1);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Waiting-queue monitor thread                                        */
/* ------------------------------------------------------------------ */
void *check_waiting_queue(void *arg) {
    (void)arg;
    time_t start_time       = time(NULL);
    time_t last_aging_check = 0;

    while (!force_shutdown) {

        /* --- timeout guard ----------------------------------------- */
        if (time(NULL) - start_time > TIMEOUT_SECONDS) {
            printf("[Monitor] Timeout reached — forcing shutdown\n");
            force_shutdown = 1;
            break;
        }

        /* --- completion check --------------------------------------- */
        pthread_mutex_lock(&task_count_lock);
        if (producer_finished && task_count == 0
                && is_empty(&high_priority) && is_empty(&medium_priority)
                && is_empty(&low_priority)  && is_empty(&waiting_queue)) {
            all_tasks_done = 1;
            pthread_mutex_unlock(&task_count_lock);
            break;
        }
        pthread_mutex_unlock(&task_count_lock);

        /* --- deadlock detection (wait-for graph DFS) ---------------- */
        if (detect_deadlock(&resource_mgr, &waiting_queue)) {
            printf("[Monitor] Deadlock detected (circular wait confirmed)! Resolving...\n");
            task_t *task = dequeue(&waiting_queue);
            if (task) {
                printf("[Monitor] Aborting Task %d to break deadlock\n", task->id);
                pthread_mutex_lock(&task_count_lock);
                task_count--;
                pthread_mutex_unlock(&task_count_lock);
                free(task->resources);
                free(task);
            }
        }

        /* --- aging check every AGING_CHECK_INTERVAL seconds --------- */
        if (time(NULL) - last_aging_check > AGING_CHECK_INTERVAL) {
            /*
             * FIX (aging requeue): check_aging() now physically removes
             * aged tasks from their current queue and re-enqueues them
             * into the correct priority queue, rather than just updating
             * the priority field in place.
             */
            check_aging(&waiting_queue,   &high_priority, &medium_priority, &low_priority);
            check_aging(&low_priority,    &high_priority, &medium_priority, &low_priority);
            check_aging(&medium_priority, &high_priority, &medium_priority, &low_priority);
            /* high_priority: tasks already at max; no-op but harmless */
            check_aging(&high_priority,   &high_priority, &medium_priority, &low_priority);
            last_aging_check = time(NULL);
        }

        /* --- retry waiting tasks ------------------------------------ */
        if (!is_empty(&waiting_queue)) {
            task_t *task = dequeue(&waiting_queue);
            if (task && can_acquire_resources(task->resources, task->resource_count)) {
                printf("[Monitor] Moving Task %d back to priority queue\n", task->id);
                switch (task->priority) {
                    case HIGH:   enqueue(&high_priority,   task); break;
                    case MEDIUM: enqueue(&medium_priority, task); break;
                    default:     enqueue(&low_priority,    task); break;
                }
            } else if (task) {
                enqueue(&waiting_queue, task);
            }
        }

        sleep(1);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  main                                                                */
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
     * Set initial resource capacities (counts[] and max_counts[] both set).
     *   Resource A: 2 instances
     *   Resource B: 3 instances
     *   Resource C: 1 instance
     */
    pthread_mutex_lock(&resource_mgr.lock);
    resource_mgr.counts[0] = resource_mgr.max_counts[0] = 2;
    resource_mgr.counts[1] = resource_mgr.max_counts[1] = 3;
    resource_mgr.counts[2] = resource_mgr.max_counts[2] = 1;
    pthread_mutex_unlock(&resource_mgr.lock);

    printf("=== Task Scheduler started ===\n");
    printf("Resources: A=%d  B=%d  C=%d\n",
           resource_mgr.max_counts[0],
           resource_mgr.max_counts[1],
           resource_mgr.max_counts[2]);

    /*
     * Demonstrate runtime resource reconfiguration (Fix 3):
     * Temporarily expand Resource C to 2 instances before the run starts.
     */
    set_resource_count(&resource_mgr, RESOURCE_C, 2);

    /* Create threads */
    pthread_t prod_thread, waiting_thread;
    pthread_t cons_threads[NUM_CONSUMERS];

    pthread_create(&prod_thread,    NULL, producer,            NULL);
    pthread_create(&waiting_thread, NULL, check_waiting_queue, NULL);
    for (int i = 0; i < NUM_CONSUMERS; i++)
        pthread_create(&cons_threads[i], NULL, consumer, NULL);

    /* Join in dependency order: producer → consumers → monitor */
    pthread_join(prod_thread, NULL);
    printf("[Main] Producer thread completed\n");

    for (int i = 0; i < NUM_CONSUMERS; i++) {
        pthread_join(cons_threads[i], NULL);
        printf("[Main] Consumer thread %d completed\n", i);
    }

    pthread_join(waiting_thread, NULL);
    printf("[Main] Waiting-queue monitor completed\n");

    /* Cleanup */
    destroy_queue(&high_priority);
    destroy_queue(&medium_priority);
    destroy_queue(&low_priority);
    destroy_queue(&waiting_queue);
    pthread_mutex_destroy(&resource_mgr.lock);

    printf("\nAll tasks completed. System exiting normally.\n");
    return 0;
}
