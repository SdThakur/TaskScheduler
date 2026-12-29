#ifndef QUEUE_H
#define QUEUE_H

#include <pthread.h>
#include <semaphore.h>
#include <time.h>

/* Priority levels: HIGH=0 (most urgent) → LOW=2 (least urgent) */
typedef enum { HIGH = 0, MEDIUM = 1, LOW = 2, PRIORITY_COUNT = 3 } priority_t;

#define NUM_RESOURCES          3   /* Number of resource types (A=0, B=1, C=2) */
#define RESOURCE_A             0
#define RESOURCE_B             1
#define RESOURCE_C             2

#define MAX_RESOURCE_INSTANCES 10  /* Maximum instances per resource */
#define MAX_TASKS              10  /* Default demo task count (stress test uses dynamic/configurable) */
#define MAX_WAITING_TASKS      128 /* Max capacity for deadlock graph snapshot */

/* How long (seconds) a task must wait before its priority is boosted */
#define AGING_THRESHOLD_SECS   5

/* Structure representing a single task */
typedef struct task {
    int id;                  /* Unique task identifier */
    priority_t priority;     /* Current priority (may be boosted by aging) */
    int duration;            /* Simulated execution duration (seconds or ms) */
    int *resources;          /* Array of resource IDs required */
    int resource_count;      /* Length of resources[] */
    time_t enqueue_time;     /* When the task entered its current queue */
    struct task *next;       /* Intrusive linked-list pointer */
} task_t;

/* Thread-safe FIFO queue */
typedef struct queue {
    task_t *front;           /* Oldest task (dequeue end) */
    task_t *rear;            /* Newest task (enqueue end) */
    int size;                /* Number of items currently in queue */
    pthread_mutex_t lock;    /* Protects front/rear/size/structure */
    sem_t items;             /* Semaphore counting items for waiting consumers */
} queue_t;

/*
 * Thread-safe Resource Manager.
 *
 * Tracks available instances (counts[]), maximum capacity (max_counts[]),
 * and the specific task/client IDs holding each instance (holders[][]).
 *
 * Using holders[res][slot] bounds tracking to max_counts[res] (<= 10),
 * completely preventing array-out-of-bounds errors regardless of how
 * large task IDs grow.
 */
typedef struct {
    pthread_mutex_t lock;
    int counts[NUM_RESOURCES];                               /* Available instances */
    int max_counts[NUM_RESOURCES];                           /* Maximum capacity (runtime-configurable) */
    int holders[NUM_RESOURCES][MAX_RESOURCE_INSTANCES];      /* IDs of tasks holding each instance (0 = free) */
    int allocated[NUM_RESOURCES][MAX_TASKS];                 /* Legacy allocation matrix for demo task IDs */
} resource_manager_t;

/* ------------------------------------------------------------------ */
/*  Queue operations                                                  */
/* ------------------------------------------------------------------ */

/** Initialise a queue to an empty state */
void init_queue(queue_t *q);

/** Enqueue task at the rear; sets task->enqueue_time to now */
void enqueue(queue_t *q, task_t *task);

/**
 * Dequeue the front task (non-blocking).
 * Returns NULL immediately if the queue is empty.
 * Atomically synchronises queue structure, size, and semaphore under lock.
 */
task_t *dequeue(queue_t *q);

/** Return non-zero if the queue is empty */
int is_empty(queue_t *q);

/** Return the current number of tasks in the queue */
int queue_size(queue_t *q);

/** Drain and free all tasks; destroy mutex and semaphore */
void destroy_queue(queue_t *q);

/* ------------------------------------------------------------------ */
/*  Resource manager & Atomic Acquisition                             */
/* ------------------------------------------------------------------ */

/** Initialise resource manager (all counts/allocations zeroed) */
void init_resource_manager(resource_manager_t *rm);

/**
 * try_acquire_resources - atomically checks and acquires all requested resources.
 * Returns 1 on success (all resources acquired), 0 on failure (none acquired).
 *
 * Eliminates TOCTOU race conditions: checking availability and decrementing
 * counts occur atomically within a single lock critical section.
 */
int try_acquire_resources(resource_manager_t *rm, const int *resources, int count, int task_id);

/**
 * release_resources - atomically releases held resources back to the pool.
 */
void release_resources(resource_manager_t *rm, const int *resources, int count, int task_id);

/**
 * Check if a task currently holds an instance of a given resource.
 */
int task_holds_resource(resource_manager_t *rm, int resource_id, int task_id);

/**
 * set_resource_count - change a resource's maximum capacity at runtime.
 * @rm:          resource manager
 * @resource_id: 0=A, 1=B, 2=C
 * @new_count:   new maximum instance count (must be >= 1 and <= MAX_RESOURCE_INSTANCES)
 *
 * Instances in use stay with their holders. After shrinking below the number
 * in use, none is available until enough of them have been released.
 * Returns 0 on success, -1 on invalid arguments.
 */
int set_resource_count(resource_manager_t *rm, int resource_id, int new_count);

/* ------------------------------------------------------------------ */
/*  Deadlock detection — wait-for graph with DFS cycle detection      */
/* ------------------------------------------------------------------ */

/**
 * detect_deadlock - check for a true circular wait among waiting tasks.
 *
 * Builds a wait-for graph: edge T1→T2 if T1 needs a resource that T2
 * (also in the waiting queue) holds. Runs DFS to detect cycles.
 * Returns 1 on confirmed circular dependency; 0 otherwise.
 */
int detect_deadlock(resource_manager_t *rm, queue_t *waiting_queue);

/* ------------------------------------------------------------------ */
/*  Aging — physical requeue between priority queues                  */
/* ------------------------------------------------------------------ */

/**
 * check_aging - scan @src and physically move aged tasks to their new queue.
 *
 * Any task in @src that has waited longer than AGING_THRESHOLD_SECS and is
 * not already at HIGH priority has its priority decremented (boosted) and is
 * atomically removed from @src and re-enqueued into @high, @medium, or @low.
 */
void check_aging(queue_t *src, queue_t *high, queue_t *medium, queue_t *low);

#endif /* QUEUE_H */
