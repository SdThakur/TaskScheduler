#include "queue.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

// Initializes the queue structure by setting the front and rear pointers to NULL,
// initializing the mutex lock for thread safety, and setting up the semaphore
// to track the number of items in the queue.
void init_queue(queue_t *q) {
    q->front = q->rear = NULL;
    pthread_mutex_init(&q->lock, NULL);
    sem_init(&q->items, 0, 0);
}

// Adds a task to the queue. This function is thread-safe and ensures that
// the task is properly added to the end of the queue while maintaining
// the integrity of the queue structure.
void enqueue(queue_t *q, task_t *task) {
    if (!task) return; // If the task is NULL, do nothing
    pthread_mutex_lock(&q->lock); // Lock the queue to ensure thread safety

    task->next = NULL; // Set the next pointer of the task to NULL
    task->enqueue_time = time(NULL); // Record the time the task was enqueued

    // If the queue is empty, set both front and rear to the new task
    if (!q->rear) {
        q->front = q->rear = task;
    } else {
        // Otherwise, add the task to the end of the queue and update the rear pointer
        q->rear->next = task;
        q->rear = task;
    }

    sem_post(&q->items); // Increment the semaphore to signal a new item in the queue
    pthread_mutex_unlock(&q->lock); // Unlock the queue
}

// Removes a task from the front of the queue. This function is thread-safe and ensures
// that the task is properly removed while maintaining the integrity of the queue structure.
task_t *dequeue(queue_t *q) {
    if (is_empty(q)) return NULL; // If the queue is empty, return NULL immediately

    sem_wait(&q->items); // Wait for an item to be available in the queue
    pthread_mutex_lock(&q->lock); // Lock the queue to ensure thread safety

    // If the front of the queue is NULL (shouldn't happen due to semaphore), return NULL
    if (!q->front) {
        pthread_mutex_unlock(&q->lock); // Unlock the queue before returning
        return NULL;
    }

    // Remove the task at the front of the queue
    task_t *task = q->front;
    q->front = q->front->next;

    // If the queue is now empty, set the rear pointer to NULL
    if (!q->front) q->rear = NULL;

    pthread_mutex_unlock(&q->lock); // Unlock the queue
    return task; // Return the dequeued task
}

// Checks if the queue is empty. This function is thread-safe and ensures
// that the check is performed without interfering with other operations on the queue.
int is_empty(queue_t *q) {
    pthread_mutex_lock(&q->lock); // Lock the queue to ensure thread safety
    int empty = (q->front == NULL); // Check if the front pointer is NULL
    pthread_mutex_unlock(&q->lock); // Unlock the queue
    return empty; // Return the result of the check
}

// Destroys the queue and frees all associated resources. This function ensures
// that all tasks in the queue are properly deallocated, and the queue structure
// is cleaned up. It is thread-safe and should be called when the queue is no
// longer needed.
void destroy_queue(queue_t *q) {
    if (!q) return; // If the queue is NULL, do nothing

    pthread_mutex_lock(&q->lock); // Lock the queue to ensure thread safety

    // Iterate through the queue and free each task
    while (q->front) {
        task_t *task = q->front; // Get the task at the front of the queue
        q->front = q->front->next; // Move the front pointer to the next task

        // Free the resources associated with the task if they were dynamically allocated
        if (task->resources) {
            free(task->resources);
        }

        // Free the task itself
        free(task);
    }

    q->rear = NULL; // Set the rear pointer to NULL as the queue is now empty
    pthread_mutex_unlock(&q->lock); // Unlock the queue

    // Destroy the mutex and semaphore associated with the queue
    pthread_mutex_destroy(&q->lock);
    sem_destroy(&q->items);
}

// Checks for aging tasks in the queue and boosts their priority if they have been waiting
// for more than 5 seconds. This function ensures that tasks do not starve in the queue.
void check_aging(queue_t *q) {
    time_t current_time = time(NULL); // Get the current time
    task_t *current = q->front; // Start from the front of the queue
    
    while (current) {
        // If the task has been waiting for more than 5 seconds
        if (current_time - current->enqueue_time > 5) {
            // BUG 9 FIX: In this enum HIGH=0, MEDIUM=1, LOW=2.
            // Numerically, HIGH is the *smallest* value, so to check
            // "not already at highest priority" we need `> HIGH` (i.e., > 0).
            // To boost toward HIGH we must *decrement* the priority value.
            // The original `< HIGH` was always false; `++` moved away from HIGH.
            if (current->priority > HIGH) {
                current->priority--; // Boost toward HIGH (lower numeric value)
                printf("Task %d priority boosted to %d due to aging\n", 
                      current->id, current->priority);
            }
            // Reset the enqueue time to the current time
            current->enqueue_time = current_time;
        }
        current = current->next; // Move to the next task in the queue
    }
}

// Initializes the resource manager structure by setting up the mutex lock
// for thread safety and initializing the resource counts and allocations to zero.
void init_resource_manager(resource_manager_t *rm) {
    pthread_mutex_init(&rm->lock, NULL); // Initialize the mutex lock
    memset(rm->counts, 0, sizeof(rm->counts)); // Set all resource counts to zero
    memset(rm->allocated, 0, sizeof(rm->allocated)); // Set all resource allocations to zero
}

// Detects potential deadlock in the system by analyzing the resource manager
// and the waiting queue. This function checks if all tasks in the waiting queue
// are blocked due to unavailable resources, which may indicate a deadlock.
int detect_deadlock(resource_manager_t *rm, queue_t *waiting_queue) {
    pthread_mutex_lock(&rm->lock); // Lock the resource manager for thread safety
    pthread_mutex_lock(&waiting_queue->lock); // Lock the waiting queue for thread safety
    
    // Variables to track the total number of waiting tasks and blocked tasks
    int total_waiting = 0;
    int total_blocked = 0;
    
    // Iterate through the waiting queue to analyze each task
    task_t *current = waiting_queue->front;
    while (current) {
        total_waiting++; // Increment the count of waiting tasks
        for (int i = 0; i < current->resource_count; i++) {
            // Check if the resource required by the task is unavailable
            if (rm->counts[current->resources[i]] == 0) {
                total_blocked++; // Increment the count of blocked tasks
                break; // No need to check further resources for this task
            }
        }
        current = current->next; // Move to the next task in the queue
    }
    
    pthread_mutex_unlock(&waiting_queue->lock); // Unlock the waiting queue
    pthread_mutex_unlock(&rm->lock); // Unlock the resource manager
    
    // If all waiting tasks are blocked, a deadlock is likely present
    return (total_waiting > 0 && total_waiting == total_blocked);
}
