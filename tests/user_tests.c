#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <assert.h>
#include "../user_space/queue.h"

#define NUM_TEST_TASKS 20

/* ================================================================== */
/*  Test 1: Queue operations & FIFO Ordering                          */
/* ================================================================== */
static void test_queue_operations(void) {
    printf("=== Test 1: Queue Operations & FIFO Ordering ===\n");
    queue_t q;
    init_queue(&q);
    assert(is_empty(&q) == 1);
    assert(queue_size(&q) == 0);

    for (int i = 1; i <= 5; i++) {
        task_t *t = malloc(sizeof(task_t));
        t->id = i;
        t->priority = HIGH;
        t->duration = 1;
        t->resource_count = 1;
        t->resources = malloc(sizeof(int));
        t->resources[0] = 0;
        t->next = NULL;
        enqueue(&q, t);
    }

    assert(queue_size(&q) == 5);
    assert(is_empty(&q) == 0);

    /* Verify strict FIFO retrieval */
    for (int i = 1; i <= 5; i++) {
        task_t *dequeued = dequeue(&q);
        assert(dequeued != NULL);
        assert(dequeued->id == i);
        free(dequeued->resources);
        free(dequeued);
    }

    assert(is_empty(&q) == 1);
    assert(dequeue(&q) == NULL); /* Empty queue returns NULL immediately */
    destroy_queue(&q);
    printf("  PASS: Enqueue/dequeue and FIFO ordering verified.\n\n");
}

/* ================================================================== */
/*  Test 2: Atomic Resource Manager & TOCTOU-Free Acquisition         */
/* ================================================================== */
static void test_resource_manager(void) {
    printf("=== Test 2: Atomic Resource Management ===\n");
    resource_manager_t rm;
    init_resource_manager(&rm);

    set_resource_count(&rm, RESOURCE_A, 2);
    set_resource_count(&rm, RESOURCE_B, 3);
    set_resource_count(&rm, RESOURCE_C, 1);

    int res_c[] = {RESOURCE_C};
    int res_ab[] = {RESOURCE_A, RESOURCE_B};

    /* Acquire single instance of Resource C */
    assert(try_acquire_resources(&rm, res_c, 1, 101) == 1);
    assert(rm.counts[RESOURCE_C] == 0);
    assert(task_holds_resource(&rm, RESOURCE_C, 101) == 1);

    /* Second acquire of Resource C must fail atomically without affecting other resources */
    assert(try_acquire_resources(&rm, res_c, 1, 102) == 0);
    assert(rm.counts[RESOURCE_C] == 0);

    /* Acquire Resource A + B */
    assert(try_acquire_resources(&rm, res_ab, 2, 103) == 1);
    assert(rm.counts[RESOURCE_A] == 1);
    assert(rm.counts[RESOURCE_B] == 2);

    /* Release resources */
    release_resources(&rm, res_c, 1, 101);
    assert(rm.counts[RESOURCE_C] == 1);
    assert(task_holds_resource(&rm, RESOURCE_C, 101) == 0);

    release_resources(&rm, res_ab, 2, 103);
    assert(rm.counts[RESOURCE_A] == 2);
    assert(rm.counts[RESOURCE_B] == 3);

    pthread_mutex_destroy(&rm.lock);
    printf("  PASS: Atomic resource acquisition & release invariants verified.\n\n");
}

/* ================================================================== */
/*  Test 3: Concurrent Producer-Consumer Thread-Safety                */
/* ================================================================== */
static queue_t sync_q;
static atomic_int items_consumed = 0;

static void *test_producer(void *arg) {
    (void)arg;
    for (int i = 0; i < NUM_TEST_TASKS; i++) {
        task_t *t = malloc(sizeof(task_t));
        t->id = i + 1;
        t->priority = i % 3;
        t->duration = 1;
        t->resource_count = 1;
        t->resources = malloc(sizeof(int));
        t->resources[0] = 0;
        t->next = NULL;
        enqueue(&sync_q, t);
        usleep(1000);
    }
    return NULL;
}

static void *test_consumer(void *arg) {
    (void)arg;
    while (items_consumed < NUM_TEST_TASKS) {
        task_t *t = dequeue(&sync_q);
        if (t) {
            atomic_fetch_add(&items_consumed, 1);
            free(t->resources);
            free(t);
        } else {
            usleep(500);
        }
    }
    return NULL;
}

static void test_concurrency(void) {
    printf("=== Test 3: Concurrent Thread-Safety ===\n");
    init_queue(&sync_q);
    items_consumed = 0;

    pthread_t prod1, prod2, cons1, cons2;
    pthread_create(&prod1, NULL, test_producer, NULL);
    pthread_create(&cons1, NULL, test_consumer, NULL);
    pthread_create(&cons2, NULL, test_consumer, NULL);

    pthread_join(prod1, NULL);
    pthread_join(cons1, NULL);
    pthread_join(cons2, NULL);

    assert(items_consumed == NUM_TEST_TASKS);
    assert(is_empty(&sync_q) == 1);
    destroy_queue(&sync_q);
    printf("  PASS: Concurrent producer/consumer safely transferred all items.\n\n");
}

/* ================================================================== */
/*  Test 4: Deadlock Detection (Wait-For Graph DFS)                    */
/* ================================================================== */
static void test_deadlock_detection(void) {
    printf("=== Test 4: Deadlock Detection (WFG DFS) ===\n");
    resource_manager_t rm;
    init_resource_manager(&rm);
    queue_t wq;
    init_queue(&wq);

    set_resource_count(&rm, RESOURCE_A, 1);
    set_resource_count(&rm, RESOURCE_B, 1);

    /*
     * Simulate circular wait:
     * Task 1 holds Resource A, waits for Resource B
     * Task 2 holds Resource B, waits for Resource A
     */
    int res_a[] = {RESOURCE_A};
    int res_b[] = {RESOURCE_B};

    assert(try_acquire_resources(&rm, res_a, 1, 1) == 1);
    assert(try_acquire_resources(&rm, res_b, 1, 2) == 1);

    task_t *t1 = malloc(sizeof(task_t));
    t1->id = 1;
    t1->priority = HIGH;
    t1->duration = 1;
    t1->resource_count = 1;
    t1->resources = malloc(sizeof(int));
    t1->resources[0] = RESOURCE_B; /* T1 needs B */
    t1->next = NULL;
    enqueue(&wq, t1);

    task_t *t2 = malloc(sizeof(task_t));
    t2->id = 2;
    t2->priority = HIGH;
    t2->duration = 1;
    t2->resource_count = 1;
    t2->resources = malloc(sizeof(int));
    t2->resources[0] = RESOURCE_A; /* T2 needs A */
    t2->next = NULL;
    enqueue(&wq, t2);

    /* Detect deadlock: T1 → T2 and T2 → T1 forms a confirmed cycle */
    int deadlock_found = detect_deadlock(&rm, &wq);
    assert(deadlock_found == 1);
    printf("  PASS: Wait-For Graph DFS correctly detected circular wait cycle.\n\n");

    /* Cleanup */
    release_resources(&rm, res_a, 1, 1);
    release_resources(&rm, res_b, 1, 2);
    destroy_queue(&wq);
    pthread_mutex_destroy(&rm.lock);
}

/* ================================================================== */
/*  Test 5: Same Resource Requested Twice by One Task                 */
/* ================================================================== */
static void test_duplicate_resource_request(void) {
    printf("=== Test 5: Duplicate Resource Requests ===\n");
    resource_manager_t rm;
    init_resource_manager(&rm);

    set_resource_count(&rm, RESOURCE_A, 2);
    set_resource_count(&rm, RESOURCE_C, 1);

    int res_cc[]  = {RESOURCE_C, RESOURCE_C};
    int res_aa[]  = {RESOURCE_A, RESOURCE_A};
    int res_aca[] = {RESOURCE_A, RESOURCE_C, RESOURCE_A};
    int res_a[]   = {RESOURCE_A};

    /* Two instances of C requested, one exists: must fail and take nothing */
    assert(try_acquire_resources(&rm, res_cc, 2, 201) == 0);
    assert(rm.counts[RESOURCE_C] == 1);
    assert(task_holds_resource(&rm, RESOURCE_C, 201) == 0);

    /* Two instances of A requested, two exist: takes both, returns both */
    assert(try_acquire_resources(&rm, res_aa, 2, 202) == 1);
    assert(rm.counts[RESOURCE_A] == 0);
    release_resources(&rm, res_aa, 2, 202);
    assert(rm.counts[RESOURCE_A] == 2);
    assert(task_holds_resource(&rm, RESOURCE_A, 202) == 0);

    /* Non-adjacent duplicates with one A already taken: must fail and take nothing */
    assert(try_acquire_resources(&rm, res_a, 1, 203) == 1);
    assert(try_acquire_resources(&rm, res_aca, 3, 204) == 0);
    assert(rm.counts[RESOURCE_A] == 1);
    assert(rm.counts[RESOURCE_C] == 1);
    release_resources(&rm, res_a, 1, 203);

    pthread_mutex_destroy(&rm.lock);
    printf("  PASS: Duplicate requests are counted in full and never over-allocate.\n\n");
}

/* ================================================================== */
/*  Test 6: Shrinking a Resource While It Is in Use                   */
/* ================================================================== */
static void test_shrink_while_held(void) {
    printf("=== Test 6: Shrinking a Resource in Use ===\n");
    resource_manager_t rm;
    init_resource_manager(&rm);
    set_resource_count(&rm, RESOURCE_A, 2);

    int res_a[] = {RESOURCE_A};

    /* Only the second slot is in use when A shrinks to one instance */
    assert(try_acquire_resources(&rm, res_a, 1, 301) == 1);
    assert(try_acquire_resources(&rm, res_a, 1, 302) == 1);
    release_resources(&rm, res_a, 1, 301);
    assert(set_resource_count(&rm, RESOURCE_A, 1) == 0);
    assert(rm.counts[RESOURCE_A] == 0);
    assert(task_holds_resource(&rm, RESOURCE_A, 302) == 1);
    release_resources(&rm, res_a, 1, 302);
    assert(rm.counts[RESOURCE_A] == 1);   /* not lost */

    /* Both instances are in use when A shrinks: free only after both releases */
    assert(set_resource_count(&rm, RESOURCE_A, 2) == 0);
    assert(try_acquire_resources(&rm, res_a, 1, 303) == 1);
    assert(try_acquire_resources(&rm, res_a, 1, 304) == 1);
    assert(set_resource_count(&rm, RESOURCE_A, 1) == 0);
    release_resources(&rm, res_a, 1, 303);
    assert(try_acquire_resources(&rm, res_a, 1, 305) == 0);
    release_resources(&rm, res_a, 1, 304);
    assert(try_acquire_resources(&rm, res_a, 1, 305) == 1);
    release_resources(&rm, res_a, 1, 305);
    assert(rm.counts[RESOURCE_A] == 1);

    pthread_mutex_destroy(&rm.lock);
    printf("  PASS: Shrinking a resource in use neither loses nor adds instances.\n\n");
}

int main(void) {
    srand((unsigned)time(NULL));

    printf("=========================================\n");
    printf("  Dual-Layer Scheduler: User Test Suite  \n");
    printf("=========================================\n\n");

    test_queue_operations();
    test_resource_manager();
    test_concurrency();
    test_deadlock_detection();
    test_duplicate_resource_request();
    test_shrink_while_held();

    printf("All user-space tests completed successfully!\n");
    return 0;
}
