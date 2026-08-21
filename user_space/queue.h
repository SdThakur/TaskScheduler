#ifndef QUEUE_H
#define QUEUE_H

#include <pthread.h>
#include <semaphore.h>
#include <time.h>

/* Priority levels: HIGH=0 (most urgent) → LOW=2 (least urgent) */
typedef enum { HIGH = 0, MEDIUM = 1, LOW = 2 } priority_t;

#define NUM_RESOURCES       3   /* Number of resource types */
#define MAX_TASKS           10  /* Maximum tasks the producer will create */

/* How long (seconds) a task must wait before its priority is boosted */
#define AGING_THRESHOLD_SECS  5

/* Structure representing a single task */
typedef struct task {
    int id;                  /* Unique task identifier */
    priority_t priority;     /* Current priority (may be boosted by aging) */
    int duration;            /* Simulated execution duration (seconds) */
    int *resources;          /* Array of resource IDs required */
    int resource_count;      /* Length of resources[] */
    time_t enqueue_time;     /* When the task entered its current queue */
    struct task *next;       /* Intrusive linked-list pointer */
} task_t;

/* Thread-safe FIFO queue */
typedef struct queue {
    task_t *front;           /* Oldest task (dequeue end) */
    task_t *rear;            /* Newest task (enqueue end) */
    pthread_mutex_t lock;    /* Protects front/rear/structure */
    sem_t items;             /* Count of items currently in queue */
} queue_t;

/*
 * Resource manager.
 *
 * allocated[res][task_id % MAX_TASKS] == 1 means the task with that id
 * currently holds an instance of resource `res`.  This matrix is used by
 * the wait-for-graph deadlock detector.
 *
 * max_counts[res] is the configured capacity (changeable at runtime via
 * set_resource_count()).  counts[res] is the number of currently free
 * instances.
 */
typedef struct {
    pthread_mutex_t lock;
    int counts[NUM_RESOURCES];                   /* Available instances */
    int max_counts[NUM_RESOURCES];               /* Maximum capacity (runtime-configurable) */
    int allocated[NUM_RESOURCES][MAX_TASKS];     /* Allocation matrix */
} resource_manager_t;

/* ------------------------------------------------------------------ */
/*  Queue operations                                                    */
/* ------------------------------------------------------------------ */

/** Initialise a queue to an empty state */
void init_queue(queue_t *q);

/** Enqueue task at the rear; sets task->enqueue_time to now */
void enqueue(queue_t *q, task_t *task);

/**
 * Dequeue the front task.
 * Returns NULL immediately if the queue is empty (non-blocking).
 */
task_t *dequeue(queue_t *q);

/** Return non-zero if the queue is empty */
int is_empty(queue_t *q);

/** Drain and free all tasks; destroy mutex and semaphore */
void destroy_queue(queue_t *q);

/* ------------------------------------------------------------------ */
/*  Resource manager                                                    */
/* ------------------------------------------------------------------ */

/** Initialise resource manager (all counts/allocations zeroed) */
void init_resource_manager(resource_manager_t *rm);

/**
 * set_resource_count - change a resource's maximum capacity at runtime.
 * @rm:          resource manager
 * @resource_id: 0=A, 1=B, 2=C
 * @new_count:   new maximum instance count (must be >= 1)
 *
 * Adjusts the available count by the same delta (increase/decrease).
 * Returns 0 on success, -1 on invalid arguments.
 */
int set_resource_count(resource_manager_t *rm, int resource_id, int new_count);

/* ------------------------------------------------------------------ */
/*  Deadlock detection — wait-for graph with DFS cycle detection        */
/* ------------------------------------------------------------------ */

/**
 * detect_deadlock - check for a true circular wait among waiting tasks.
 *
 * Builds a wait-for graph: edge T1→T2 if T1 needs a resource that T2
 * (also in the waiting queue) holds.  Runs DFS to find a back-edge
 * (cycle).  Returns 1 only on a confirmed circular dependency; returns 0
 * for mere resource contention (blocked by a running task).
 */
int detect_deadlock(resource_manager_t *rm, queue_t *waiting_queue);

/* ------------------------------------------------------------------ */
/*  Aging — physical requeue between priority queues                    */
/* ------------------------------------------------------------------ */

/**
 * check_aging - scan @src and physically move aged tasks to their new queue.
 *
 * Any task in @src that has waited longer than AGING_THRESHOLD_SECS and is
 * not already at HIGH priority has its priority decremented (boosted) and is
 * removed from @src and re-enqueued into @high, @medium, or @low as
 * appropriate.  Tasks that do not qualify stay in @src with their original
 * enqueue_time preserved.
 *
 * This replaces the old in-place priority update that left tasks physically
 * in the wrong queue.
 */
void check_aging(queue_t *src, queue_t *high, queue_t *medium, queue_t *low);

#endif /* QUEUE_H */
