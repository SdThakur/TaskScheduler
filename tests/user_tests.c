#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include "../user_space/queue.h"

#define NUM_TESTS 5
#define NUM_RESOURCES 3

void test_queue_operations() {
    printf("=== Testing Basic Queue Operations ===\n");
    queue_t q;
    init_queue(&q);

    // Test 1: Enqueue and dequeue single task
    task_t *task1 = malloc(sizeof(task_t));
    task1->id = 1;
    task1->priority = HIGH;
    task1->duration = 1;
    task1->resource_count = 2;
    task1->resources = malloc(2 * sizeof(int));
    task1->resources[0] = 0;
    task1->resources[1] = 1;

    enqueue(&q, task1);
    printf("Enqueued task %d\n", task1->id);

    task_t *dequeued = dequeue(&q);
    printf("Dequeued task %d\n", dequeued->id);
    free(dequeued->resources);
    free(dequeued);

    // Test 2: Multiple tasks
    for (int i = 2; i <= 5; i++) {
        task_t *task = malloc(sizeof(task_t));
        task->id = i;
        task->priority = i % 3; // Vary priorities
        task->duration = rand() % 3 + 1;
        task->resource_count = rand() % 2 + 1;
        task->resources = malloc(task->resource_count * sizeof(int));
        for (int j = 0; j < task->resource_count; j++) {
            task->resources[j] = rand() % NUM_RESOURCES;
        }
        enqueue(&q, task);
        printf("Enqueued task %d with priority %d\n", task->id, task->priority);
    }

    // Test 3: Dequeue all
    while (!is_empty(&q)) {
        task_t *task = dequeue(&q);
        printf("Dequeued task %d with priority %d\n", task->id, task->priority);
        free(task->resources);
        free(task);
    }

    destroy_queue(&q);
    printf("Queue tests completed successfully!\n\n");
}

void *producer_thread(void *arg) {
    queue_t *queue = (queue_t *)arg;
    for (int i = 0; i < NUM_TESTS; i++) {
        task_t *task = malloc(sizeof(task_t));
        task->id = 100 + i;
        task->priority = rand() % 3;
        task->duration = rand() % 3 + 1;
        task->resource_count = rand() % 2 + 1;
        task->resources = malloc(task->resource_count * sizeof(int));
        for (int j = 0; j < task->resource_count; j++) {
            task->resources[j] = rand() % NUM_RESOURCES;
        }
        
        enqueue(queue, task);
        printf("Producer: Enqueued task %d (priority: %d)\n", task->id, task->priority);
        sleep(1);
    }
    return NULL;
}

void *consumer_thread(void *arg) {
    queue_t *queue = (queue_t *)arg;
    for (int i = 0; i < NUM_TESTS; i++) {
        task_t *task = dequeue(queue);
        if (task) {
            printf("Consumer: Processing task %d (priority: %d, duration: %ds)\n", 
                   task->id, task->priority, task->duration);
            sleep(task->duration);
            printf("Consumer: Completed task %d\n", task->id);
            free(task->resources);
            free(task);
        }
    }
    return NULL;
}

void test_thread_safety() {
    printf("=== Testing Thread Safety ===\n");
    queue_t q;
    init_queue(&q);

    pthread_t producer, consumer;
    pthread_create(&producer, NULL, producer_thread, &q);
    pthread_create(&consumer, NULL, consumer_thread, &q);

    pthread_join(producer, NULL);
    pthread_join(consumer, NULL);

    destroy_queue(&q);
    printf("Thread safety tests completed successfully!\n\n");
}


int main() {
    srand(time(NULL));
    
    printf("Starting User-Space Scheduler Tests\n");
    printf("==================================\n\n");
    
    test_queue_operations();
    test_thread_safety();
    
    printf("All user-space tests completed successfully!\n");
    return 0;
}
