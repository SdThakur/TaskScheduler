#include "queue.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* ================================================================== */
/*  Basic queue operations                                            */
/* ================================================================== */

void init_queue(queue_t *q) {
    if (!q) return;
    q->front = q->rear = NULL;
    q->size = 0;
    pthread_mutex_init(&q->lock, NULL);
    sem_init(&q->items, 0, 0);
}

void enqueue(queue_t *q, task_t *task) {
    if (!q || !task) return;
    pthread_mutex_lock(&q->lock);

    task->next = NULL;
    task->enqueue_time = time(NULL);

    if (!q->rear) {
        q->front = q->rear = task;
    } else {
        q->rear->next = task;
        q->rear = task;
    }
    q->size++;

    sem_post(&q->items);
    pthread_mutex_unlock(&q->lock);
}

task_t *dequeue(queue_t *q) {
    if (!q) return NULL;
    pthread_mutex_lock(&q->lock);

    if (!q->front) {
        pthread_mutex_unlock(&q->lock);
        return NULL;
    }

    /* Synchronise semaphore under the lock */
    sem_trywait(&q->items);

    task_t *task = q->front;
    q->front = q->front->next;
    if (!q->front)
        q->rear = NULL;
    task->next = NULL;
    q->size--;

    pthread_mutex_unlock(&q->lock);
    return task;
}

int is_empty(queue_t *q) {
    if (!q) return 1;
    pthread_mutex_lock(&q->lock);
    int empty = (q->front == NULL);
    pthread_mutex_unlock(&q->lock);
    return empty;
}

int queue_size(queue_t *q) {
    if (!q) return 0;
    pthread_mutex_lock(&q->lock);
    int s = q->size;
    pthread_mutex_unlock(&q->lock);
    return s;
}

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
    q->size = 0;
    pthread_mutex_unlock(&q->lock);

    pthread_mutex_destroy(&q->lock);
    sem_destroy(&q->items);
}

/* ================================================================== */
/*  Resource manager                                                  */
/* ================================================================== */

void init_resource_manager(resource_manager_t *rm) {
    if (!rm) return;
    pthread_mutex_init(&rm->lock, NULL);
    memset(rm->counts,     0, sizeof(rm->counts));
    memset(rm->max_counts, 0, sizeof(rm->max_counts));
    memset(rm->holders,    0, sizeof(rm->holders));
    memset(rm->allocated,  0, sizeof(rm->allocated));
}

/*
 * Recompute the free count from the slots in use. All slots are counted, not
 * just the first max_counts[res], because shrinking a resource can leave
 * holders in the slots above the new limit. Caller must hold rm->lock.
 */
static void update_free_count(resource_manager_t *rm, int res) {
    int held = 0;
    for (int slot = 0; slot < MAX_RESOURCE_INSTANCES; slot++) {
        if (rm->holders[res][slot] != 0)
            held++;
    }
    int available = rm->max_counts[res] - held;
    rm->counts[res] = available > 0 ? available : 0;
}

int set_resource_count(resource_manager_t *rm, int resource_id, int new_count) {
    if (!rm || resource_id < 0 || resource_id >= NUM_RESOURCES ||
        new_count < 1 || new_count > MAX_RESOURCE_INSTANCES) {
        return -1;
    }

    pthread_mutex_lock(&rm->lock);

    rm->max_counts[resource_id] = new_count;
    update_free_count(rm, resource_id);

    pthread_mutex_unlock(&rm->lock);
    return 0;
}

/*
 * try_acquire_resources - atomic check-and-acquire to prevent TOCTOU races.
 */
int try_acquire_resources(resource_manager_t *rm, const int *resources, int count, int task_id) {
    if (!rm || !resources || count <= 0) return 0;

    /* A task may list the same resource more than once, so total the demand per type */
    int needed[NUM_RESOURCES] = {0};
    for (int i = 0; i < count; i++) {
        int res = resources[i];
        if (res < 0 || res >= NUM_RESOURCES) return 0;
        needed[res]++;
    }

    pthread_mutex_lock(&rm->lock);

    /* Phase 1: All-or-nothing availability check against the total demand */
    for (int res = 0; res < NUM_RESOURCES; res++) {
        if (rm->counts[res] < needed[res]) {
            pthread_mutex_unlock(&rm->lock);
            return 0; /* Unavailable — acquire none */
        }
    }

    /* Phase 2: Atomic acquisition of all requested resources */
    for (int i = 0; i < count; i++) {
        int res = resources[i];
        rm->counts[res]--;

        /* Record holder in first empty slot */
        for (int slot = 0; slot < rm->max_counts[res]; slot++) {
            if (rm->holders[res][slot] == 0) {
                rm->holders[res][slot] = task_id;
                break;
            }
        }
        if (task_id < MAX_TASKS)
            rm->allocated[res][task_id] = 1;
    }

    pthread_mutex_unlock(&rm->lock);
    return 1;
}

/*
 * release_resources - atomically return held resources to the pool.
 */
void release_resources(resource_manager_t *rm, const int *resources, int count, int task_id) {
    if (!rm || !resources || count <= 0) return;

    pthread_mutex_lock(&rm->lock);

    for (int i = 0; i < count; i++) {
        int res = resources[i];
        if (res < 0 || res >= NUM_RESOURCES) continue;

        /* Find and clear holder entry */
        for (int slot = 0; slot < MAX_RESOURCE_INSTANCES; slot++) {
            if (rm->holders[res][slot] == task_id) {
                rm->holders[res][slot] = 0;
                update_free_count(rm, res);
                break;
            }
        }

        if (task_id < MAX_TASKS)
            rm->allocated[res][task_id] = 0;
    }

    pthread_mutex_unlock(&rm->lock);
}

int task_holds_resource(resource_manager_t *rm, int resource_id, int task_id) {
    if (!rm || resource_id < 0 || resource_id >= NUM_RESOURCES) return 0;

    for (int slot = 0; slot < MAX_RESOURCE_INSTANCES; slot++) {
        if (rm->holders[resource_id][slot] == task_id)
            return 1;
    }
    return 0;
}

/* ================================================================== */
/*  Aging — physical requeue between priority queues                  */
/* ================================================================== */

static int extract_aged(queue_t *q, task_t *out[], int max_out, time_t now) {
    int n = 0;
    pthread_mutex_lock(&q->lock);

    task_t *cur  = q->front;
    task_t *prev = NULL;

    while (cur && n < max_out) {
        task_t *next_node = cur->next;

        if (now - cur->enqueue_time > AGING_THRESHOLD_SECS && cur->priority > HIGH) {
            sem_trywait(&q->items);

            /* Unlink cur */
            if (prev) prev->next = next_node;
            else      q->front   = next_node;
            if (cur == q->rear) q->rear = prev;

            cur->next = NULL;
            q->size--;
            out[n++] = cur;
        } else {
            prev = cur;
        }
        cur = next_node;
    }

    pthread_mutex_unlock(&q->lock);
    return n;
}

void check_aging(queue_t *src, queue_t *high, queue_t *medium, queue_t *low) {
    if (!src || !high || !medium || !low) return;

    task_t *aged[MAX_WAITING_TASKS];
    time_t now = time(NULL);

    int n = extract_aged(src, aged, MAX_WAITING_TASKS, now);

    for (int i = 0; i < n; i++) {
        task_t *t = aged[i];
        t->priority--;  /* Boost priority toward HIGH (0) */
        printf("[Aging] Task %d priority boosted to %d\n", t->id, t->priority);

        switch (t->priority) {
            case HIGH:   enqueue(high,   t); break;
            case MEDIUM: enqueue(medium, t); break;
            default:     enqueue(low,    t); break;
        }
    }
}

/* ================================================================== */
/*  Deadlock detection — Wait-For Graph (WFG) DFS                     */
/* ================================================================== */

static int dfs_has_cycle(int node,
                         int adj[][MAX_WAITING_TASKS], int adj_sz[],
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
            return 1;   /* Back-edge found → cycle confirmed */
        }
    }

    on_stack[node] = 0;
    return 0;
}

int detect_deadlock(resource_manager_t *rm, queue_t *waiting_queue) {
    if (!rm || !waiting_queue) return 0;

    pthread_mutex_lock(&rm->lock);
    pthread_mutex_lock(&waiting_queue->lock);

    /* 1. Snapshot tasks currently waiting */
    task_t *wt[MAX_WAITING_TASKS];
    int n = 0;
    for (task_t *cur = waiting_queue->front; cur && n < MAX_WAITING_TASKS; cur = cur->next) {
        wt[n++] = cur;
    }

    if (n <= 1) {
        pthread_mutex_unlock(&waiting_queue->lock);
        pthread_mutex_unlock(&rm->lock);
        return 0;
    }

    /* 2. Build Wait-For Graph: Edge i → j means task i waits for resource held by waiting task j */
    int adj[MAX_WAITING_TASKS][MAX_WAITING_TASKS];
    int adj_sz[MAX_WAITING_TASKS];
    memset(adj,    0, sizeof(adj));
    memset(adj_sz, 0, sizeof(adj_sz));

    for (int i = 0; i < n; i++) {
        task_t *ti = wt[i];
        for (int r = 0; r < ti->resource_count; r++) {
            int res = ti->resources[r];
            if (res < 0 || res >= NUM_RESOURCES) continue;
            if (rm->counts[res] > 0) continue; /* Not exhausted */

            /* Check if any task in wt[] holds this exhausted resource */
            for (int j = 0; j < n; j++) {
                if (i == j) continue;
                task_t *tj = wt[j];
                if (task_holds_resource(rm, res, tj->id)) {
                    if (adj_sz[i] < MAX_WAITING_TASKS) {
                        adj[i][adj_sz[i]++] = j;
                    }
                }
            }
        }
    }

    pthread_mutex_unlock(&waiting_queue->lock);
    pthread_mutex_unlock(&rm->lock);

    /* 3. Run DFS cycle detection */
    int visited[MAX_WAITING_TASKS]  = {0};
    int on_stack[MAX_WAITING_TASKS] = {0};

    for (int i = 0; i < n; i++) {
        if (!visited[i]) {
            if (dfs_has_cycle(i, adj, adj_sz, n, visited, on_stack))
                return 1;   /* Deadlock cycle detected */
        }
    }

    return 0;
}
