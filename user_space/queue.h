#ifndef QUEUE_H
#define QUEUE_H

#include <pthread.h>
#include <semaphore.h>
#include <time.h>

// Enum to represent task priority levels
typedef enum { HIGH, MEDIUM, LOW } priority_t;

#define NUM_RESOURCES 3  // Number of available resource types
#define MAX_TASKS 10     // Maximum number of tasks in the system

// Structure to represent a task in the system
typedef struct task {
    int id;                     // Unique identifier for the task
    priority_t priority;        // Priority level of the task
    int duration;               // Duration of the task
    int *resources;             // Array of resources required by the task
    int resource_count;         // Number of resources required
    time_t enqueue_time;        // Time when the task was added to the queue
    struct task *next;          // Pointer to the next task in the queue
} task_t;

// Structure to represent a task queue
typedef struct queue {
    task_t *front;              // Pointer to the front of the queue
    task_t *rear;               // Pointer to the rear of the queue
    pthread_mutex_t lock;       // Mutex to protect queue operations
    sem_t items;                // Semaphore to track the number of tasks in the queue
} queue_t;

// Structure to manage resources in the system
typedef struct {
    pthread_mutex_t lock;       // Mutex to protect resource operations
    int counts[NUM_RESOURCES];  // Array to track the count of each resource type
    int allocated[NUM_RESOURCES][MAX_TASKS];  // Matrix to track resource allocation to tasks
} resource_manager_t;

// Function to initialize a queue
void init_queue(queue_t *q);

// Function to add a task to the queue
void enqueue(queue_t *q, task_t *task);

// Function to remove and return a task from the queue
task_t *dequeue(queue_t *q);

// Function to check if the queue is empty
int is_empty(queue_t *q);

// Function to destroy a queue and release resources
void destroy_queue(queue_t *q);

// Function to initialize the resource manager
void init_resource_manager(resource_manager_t *rm);

// Function to detect deadlocks in the system
int detect_deadlock(resource_manager_t *rm, queue_t *waiting_queue);

// Function to check and handle task aging in the queue
void check_aging(queue_t *q);

#endif /* QUEUE_H */
