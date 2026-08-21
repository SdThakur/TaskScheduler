#include "queue.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* ================================================================== */
/*  Basic queue operations                                             */
/* ================================================================== */

// Initialises the queue structure: front/rear to NULL, mutex, semaphore.
void init_queue(queue_t *q) {
    q->front = q->rear = NULL;
    pthread_mutex_init(&q->lock, NULL);
    sem_init(&q->items, 0, 0);
}

// Adds a task to the rear of the queue (thread-safe).
// Records the current time as the task's enqueue_time.
void enqueue(queue_t *q, task_t *task) {
    if (!task) return;
    pthread_mutex_lock(&q->lock);

    task->next = NULL;
    task->enqueue_time = time(NULL);

    if (!q->rear) {
        q->front = q->rear = task;
    } else {
        q->rear->next = task;
        q->rear = task;
    }

    sem_post(&q->items);
    pthread_mutex_unlock(&q->lock);
}

/*
 * enqueue_preserve — internal helper used by check_aging().
 *
 * Identical to enqueue() but does NOT reset task->enqueue_time.
 * Used when a task stays in the same queue after an aging scan so that
 * its aging clock keeps running from when it originally arrived.
 */
static void enqueue_preserve(queue_t *q, task_t *task) {
    if (!task) return;
    pthread_mutex_lock(&q->lock);

    task->next = NULL;
    /* enqueue_time intentionally NOT updated */

    if (!q->rear) {
        q->front = q->rear = task;
    } else {
        q->rear->next = task;
        q->rear = task;
    }

    sem_post(&q->items);
    pthread_mutex_unlock(&q->lock);
}

// Removes and returns the front task.  Returns NULL if queue is empty.
task_t *dequeue(queue_t *q) {
    /* Non-blocking check first: avoid blocking on an empty queue */
    if (sem_trywait(&q->items) != 0)
        return NULL;   /* queue is empty */

    pthread_mutex_lock(&q->lock);

    task_t *task = q->front;
    if (task) {
        q->front = q->front->next;
        if (!q->front)
            q->rear = NULL;
        task->next = NULL;
    }

    pthread_mutex_unlock(&q->lock);
    return task;
}

// Returns non-zero if the queue is empty (thread-safe snapshot).
int is_empty(queue_t *q) {
    pthread_mutex_lock(&q->lock);
    int empty = (q->front == NULL);
    pthread_mutex_unlock(&q->lock);
    return empty;
}

// Drains and frees all remaining tasks, then destroys the mutex/semaphore.
void destroy_queue(queue_t *q) {
    if (!q) return;

    pthread_mutex_lock(&q->lock);
    while (q->front) {
        task_t *task = q->front;
        q->front = q->front->next;
        free(task->resources);
        free(task);
    }
    q->rear = NULL;
    pthread_mutex_unlock(&q->lock);

    pthread_mutex_destroy(&q->lock);
    sem_destroy(&q->items);
}

/* ================================================================== */
/*  Resource manager                                                   */
/* ================================================================== */

// Initialises the resource manager: zeroes all counts and the allocation matrix.
void init_resource_manager(resource_manager_t *rm) {
    pthread_mutex_init(&rm->lock, NULL);
    memset(rm->counts,     0, sizeof(rm->counts));
    memset(rm->max_counts, 0, sizeof(rm->max_counts));
    memset(rm->allocated,  0, sizeof(rm->allocated));
}

/*
 * set_resource_count — change a resource's capacity at runtime.
 *
 * Adjusts max_counts[resource_id] to new_count and shifts the available
 * count by the same delta.  If the delta would make the available count
 * negative (more already-allocated than the new maximum allows) it is
 * clamped to 0.
 *
 * Returns 0 on success, -1 on invalid arguments.
 */
int set_resource_count(resource_manager_t *rm, int resource_id, int new_count) {
    if (!rm || resource_id < 0 || resource_id >= NUM_RESOURCES || new_count < 1) {
        fprintf(stderr, "[ResourceMgr] set_resource_count: invalid args "
                "(resource_id=%d, new_count=%d)\n", resource_id, new_count);
        return -1;
    }

    pthread_mutex_lock(&rm->lock);

    int old_max   = rm->max_counts[resource_id];
    int delta     = new_count - old_max;

    rm->max_counts[resource_id]  = new_count;
    rm->counts[resource_id]     += delta;

    /* Clamp: can't have more free instances than the new maximum */
    if (rm->counts[resource_id] > new_count)
        rm->counts[resource_id] = new_count;
    /* Clamp: can't go negative (outstanding allocations stay) */
    if (rm->counts[resource_id] < 0)
        rm->counts[resource_id] = 0;

    pthread_mutex_unlock(&rm->lock);

    printf("[ResourceMgr] Resource %d capacity: %d → %d "
           "(available now: %d)\n",
           resource_id, old_max, new_count, rm->counts[resource_id]);
    return 0;
}

/* ================================================================== */
/*  Aging — physical requeue between priority queues                   */
/* ================================================================== */

/*
 * extract_aged — atomically remove all age-qualified tasks from @q.
 *
 * Walks the linked list under @q->lock.  For each task that qualifies
 * (waited > AGING_THRESHOLD_SECS AND priority > HIGH):
 *
 *   1. Tries sem_trywait() to atomically "claim" the semaphore slot.
 *      If a consumer already claimed the slot (sem count already 0 for
 *      this item), the task is left in the list for the consumer.
 *   2. On success, unlinks the task from the list.
 *
 * Returns the number of tasks extracted (stored in out[]).
 */
static int extract_aged(queue_t *q, task_t *out[], int max, time_t now) {
    int n = 0;
    pthread_mutex_lock(&q->lock);

    task_t *cur  = q->front;
    task_t *prev = NULL;

    while (cur && n < max) {
        task_t *next_node = cur->next;

        if (now - cur->enqueue_time > AGING_THRESHOLD_SECS
                && cur->priority > HIGH) {
            /*
             * Atomically claim the semaphore count for this item.
             * sem_trywait() fails with EAGAIN if a consumer already
             * claimed it (sem count == 0).  In that case we leave the
             * item for the consumer to dequeue normally.
             */
            if (sem_trywait(&q->items) == 0) {
                /* Unlink from list */
                if (prev) prev->next  = next_node;
                else       q->front   = next_node;
                if (cur == q->rear)    q->rear = prev;
                cur->next = NULL;
                out[n++]  = cur;
                /* prev stays the same — we removed cur */
            } else {
                prev = cur;
            }
        } else {
            prev = cur;
        }
        cur = next_node;
    }

    pthread_mutex_unlock(&q->lock);
    return n;
}

/*
 * check_aging — scan @src and physically move aged tasks to their correct
 *               priority queue.
 *
 * Tasks that qualify are extracted from @src (atomically, without races),
 * have their priority decremented, and are enqueued into @high, @medium,
 * or @low as appropriate.  Tasks that do not qualify are put back into
 * @src with their original enqueue_time preserved via enqueue_preserve().
 */
void check_aging(queue_t *src, queue_t *high, queue_t *medium, queue_t *low) {
    task_t *aged[MAX_TASKS];
    time_t  now = time(NULL);

    int n = extract_aged(src, aged, MAX_TASKS, now);

    for (int i = 0; i < n; i++) {
        task_t *t = aged[i];
        t->priority--;  /* boost toward HIGH (numerically smaller value) */
        printf("[Aging] Task %d priority boosted to %d\n", t->id, t->priority);

        /* Re-enqueue into the correct priority queue.
         * enqueue() sets a fresh enqueue_time so the aging clock resets. */
        switch (t->priority) {
            case HIGH:   enqueue(high,   t); break;
            case MEDIUM: enqueue(medium, t); break;
            default:     enqueue(low,    t); break;
        }
    }
}

/* ================================================================== */
/*  Deadlock detection — wait-for graph with DFS cycle detection       */
/* ================================================================== */

/*
 * DFS helper for cycle detection on the wait-for graph.
 *
 * adj[i][]  : adjacency list for node i (indices into the wt[] snapshot)
 * adj_sz[i] : number of neighbours of node i
 * visited[] : set of nodes whose subtrees have been fully explored
 * on_stack[]: set of nodes on the current DFS path
 *
 * Returns 1 if a back-edge (cycle) is found, 0 otherwise.
 */
static int dfs_has_cycle(int node,
                         int adj[][MAX_TASKS], int adj_sz[],
                         int n,
                         int *visited, int *on_stack)
{
    visited[node]  = 1;
    on_stack[node] = 1;

    for (int i = 0; i < adj_sz[node]; i++) {
        int nb = adj[node][i];
        if (nb < 0 || nb >= n) continue;
        if (!visited[nb]) {
            if (dfs_has_cycle(nb, adj, adj_sz, n, visited, on_stack))
                return 1;
        } else if (on_stack[nb]) {
            return 1;   /* back-edge → cycle → deadlock */
        }
    }

    on_stack[node] = 0;
    return 0;
}

/*
 * detect_deadlock — proper circular-wait detection via a wait-for graph.
 *
 * Algorithm
 * ---------
 *  1. Snapshot all tasks currently in @waiting_queue (nodes of the graph).
 *  2. For each waiting task T_i:
 *       for each resource R that T_i needs and that is fully exhausted:
 *         for each task T_j (also waiting) that holds R
 *           (determined via rm->allocated[R][T_j->id % MAX_TASKS]):
 *           add directed edge T_i → T_j
 *  3. Run DFS to find a back-edge (cycle) in the graph.
 *  4. Return 1 only if a cycle exists; 0 for ordinary contention.
 *
 * This replaces the old heuristic that returned 1 whenever all waiting
 * tasks were blocked — which produced false positives when tasks were
 * merely blocked by running (non-waiting) tasks.
 */
int detect_deadlock(resource_manager_t *rm, queue_t *waiting_queue) {
    pthread_mutex_lock(&rm->lock);
    pthread_mutex_lock(&waiting_queue->lock);

    /* --- 1. Snapshot waiting tasks ---------------------------------- */
    task_t *wt[MAX_TASKS];
    int n = 0;
    for (task_t *cur = waiting_queue->front; cur && n < MAX_TASKS; cur = cur->next)
        wt[n++] = cur;

    if (n == 0) {
        pthread_mutex_unlock(&waiting_queue->lock);
        pthread_mutex_unlock(&rm->lock);
        return 0;
    }

    /* --- 2. Build wait-for graph ------------------------------------- */
    int adj[MAX_TASKS][MAX_TASKS];
    int adj_sz[MAX_TASKS];
    memset(adj,    0, sizeof(adj));
    memset(adj_sz, 0, sizeof(adj_sz));

    for (int i = 0; i < n; i++) {
        task_t *ti = wt[i];

        for (int r = 0; r < ti->resource_count; r++) {
            int res = ti->resources[r];
            if (res < 0 || res >= NUM_RESOURCES) continue;

            /* Only create edges for truly exhausted resources.
             * If any instance is free, ti is not genuinely blocked. */
            if (rm->counts[res] > 0) continue;

            /* Find waiting tasks that hold this resource */
            for (int j = 0; j < n; j++) {
                if (i == j) continue;
                task_t *tj = wt[j];
                int idx = tj->id % MAX_TASKS;
                if (rm->allocated[res][idx]) {
                    /* T_i waits for T_j: add edge i → j */
                    if (adj_sz[i] < MAX_TASKS)
                        adj[i][adj_sz[i]++] = j;
                }
            }
        }
    }

    pthread_mutex_unlock(&waiting_queue->lock);
    pthread_mutex_unlock(&rm->lock);

    /* --- 3. DFS cycle detection -------------------------------------- */
    int visited[MAX_TASKS]  = {0};
    int on_stack[MAX_TASKS] = {0};

    for (int i = 0; i < n; i++) {
        if (!visited[i]) {
            if (dfs_has_cycle(i, adj, adj_sz, n, visited, on_stack))
                return 1;   /* cycle found → deadlock */
        }
    }

    return 0;   /* no cycle → no deadlock */
}
