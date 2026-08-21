/*
 * kernel_tests.c — Test suite for the kernel-space scheduler.
 *
 * All operations are performed through the /dev/kscheduler character device
 * using ioctl().  This replaces the previous hardcoded syscall numbers
 * (449–452) which required patching the kernel's syscall table.  The ioctl
 * approach works on any unmodified Linux kernel that has the kqueue module
 * loaded.
 *
 * Usage:
 *   sudo insmod ../kernel_space/kqueue.ko
 *   sudo ./kernel_test           # run as root (ioctl needs rw on /dev/kscheduler)
 *   sudo rmmod kqueue
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

/* Shared ioctl interface — structs and command numbers */
#include "../kernel_space/kqueue_ioctl.h"

/* ------------------------------------------------------------------ */
/*  Priority enum matching kqueue.h (HIGH=0 is most urgent)           */
/* ------------------------------------------------------------------ */
typedef enum {
    HIGH   = 0,   /* Matches PRIORITY_HIGH   in kqueue.h */
    MEDIUM = 1,   /* Matches PRIORITY_MEDIUM in kqueue.h */
    LOW    = 2    /* Matches PRIORITY_LOW    in kqueue.h */
} priority_t;

/* ------------------------------------------------------------------ */
/*  Device handle                                                       */
/* ------------------------------------------------------------------ */
static int dev_fd = -1;

static int setup_device(void)
{
    dev_fd = open(KSCHEDULER_DEVICE, O_RDWR);
    if (dev_fd < 0) {
        perror("open " KSCHEDULER_DEVICE);
        fprintf(stderr,
                "Hint: make sure the kqueue module is loaded:\n"
                "  sudo insmod ../kernel_space/kqueue.ko\n"
                "  ls -l /dev/kscheduler\n");
        return -1;
    }
    return 0;
}

static void teardown_device(void)
{
    if (dev_fd >= 0) {
        close(dev_fd);
        dev_fd = -1;
    }
}

/* ------------------------------------------------------------------ */
/*  ioctl wrapper helpers                                               */
/* ------------------------------------------------------------------ */

static long add_task_ioctl(int priority, int duration,
                           const int *resources, int resource_count)
{
    struct ioctl_add_task_args args = {0};
    args.priority       = priority;
    args.duration       = duration;
    args.resource_count = resource_count;
    for (int i = 0; i < resource_count && i < IOCTL_NUM_RESOURCES; i++)
        args.resources[i] = resources[i];

    if (ioctl(dev_fd, IOCTL_ADD_TASK, &args) < 0)
        return -errno;
    return args.result;   /* task ID */
}

static long schedule_ioctl(void)
{
    if (ioctl(dev_fd, IOCTL_SCHEDULE, NULL) < 0)
        return -errno;
    return 0;
}

static long acquire_resources_ioctl(const int *resources, int resource_count)
{
    struct ioctl_resource_args args = {0};
    args.resource_count = resource_count;
    for (int i = 0; i < resource_count && i < IOCTL_NUM_RESOURCES; i++)
        args.resources[i] = resources[i];

    if (ioctl(dev_fd, IOCTL_ACQUIRE_RES, &args) < 0)
        return -errno;
    return 0;
}

static long release_resources_ioctl(const int *resources, int resource_count)
{
    struct ioctl_resource_args args = {0};
    args.resource_count = resource_count;
    for (int i = 0; i < resource_count && i < IOCTL_NUM_RESOURCES; i++)
        args.resources[i] = resources[i];

    if (ioctl(dev_fd, IOCTL_RELEASE_RES, &args) < 0)
        return -errno;
    return 0;
}

static long set_resource_count_ioctl(int resource_id, int new_count)
{
    struct ioctl_set_resource_args args = {0};
    args.resource_id = resource_id;
    args.new_count   = new_count;

    if (ioctl(dev_fd, IOCTL_SET_RES_COUNT, &args) < 0)
        return -errno;
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Test helpers                                                        */
/* ------------------------------------------------------------------ */
#define PASS(fmt, ...) printf("  PASS: " fmt "\n", ##__VA_ARGS__)
#define FAIL(fmt, ...) printf("  FAIL: " fmt "\n", ##__VA_ARGS__)

/* ================================================================== */
/*  Test 1 — System call interface via ioctl                           */
/* ================================================================== */
static void test_system_calls(void)
{
    printf("=== Test 1: ioctl Interface ===\n");

    int res_ab[] = {0, 1};
    int res_b[]  = {1};
    int res_c[]  = {2};

    long task1 = add_task_ioctl(HIGH,   2000, res_ab, 2);
    long task2 = add_task_ioctl(MEDIUM, 3000, res_b,  1);
    long task3 = add_task_ioctl(LOW,    1000, res_c,  1);

    if (task1 > 0) PASS("Added HIGH   task (ID=%ld, needs A+B)", task1);
    else           FAIL("Add HIGH task failed (errno=%d)", errno);

    if (task2 > 0) PASS("Added MEDIUM task (ID=%ld, needs B)", task2);
    else           FAIL("Add MEDIUM task failed (errno=%d)", errno);

    if (task3 > 0) PASS("Added LOW    task (ID=%ld, needs C)", task3);
    else           FAIL("Add LOW task failed (errno=%d)", errno);

    /* Acquire and release resource A+B */
    if (acquire_resources_ioctl(res_ab, 2) == 0) {
        PASS("Acquired resources A and B");
        release_resources_ioctl(res_ab, 2);
        printf("  INFO: Released resources A and B\n");
    } else {
        FAIL("Failed to acquire A+B (errno=%d)", errno);
    }

    long ret = schedule_ioctl();
    if (ret == 0) PASS("Scheduler started");
    else          FAIL("schedule_tasks failed (ret=%ld, errno=%d)", ret, errno);

    printf("\n");
}

/* ================================================================== */
/*  Test 2 — Invalid input handling                                    */
/* ================================================================== */
static void test_invalid_inputs(void)
{
    printf("=== Test 2: Invalid Input Handling ===\n");

    int valid_res[] = {0};

    /* Invalid priority */
    long ret = add_task_ioctl(5, 1000, valid_res, 1);
    if (ret < 0 && errno == EINVAL)
        PASS("Rejected invalid priority 5 (EINVAL)");
    else
        FAIL("Expected EINVAL for priority 5 (got %ld, errno=%d)", ret, errno);

    /* Negative duration */
    ret = add_task_ioctl(HIGH, -100, valid_res, 1);
    if (ret < 0 && errno == EINVAL)
        PASS("Rejected negative duration -100 (EINVAL)");
    else
        FAIL("Expected EINVAL for duration -100 (got %ld, errno=%d)", ret, errno);

    /* Resource count too large */
    ret = add_task_ioctl(HIGH, 1000, valid_res, IOCTL_NUM_RESOURCES + 1);
    if (ret < 0 && errno == EINVAL)
        PASS("Rejected resource_count=%d (EINVAL)", IOCTL_NUM_RESOURCES + 1);
    else
        FAIL("Expected EINVAL for count=%d (got %ld)", IOCTL_NUM_RESOURCES + 1, ret);

    /* Invalid resource ID */
    int bad_res[] = {IOCTL_NUM_RESOURCES};  /* out of range */
    ret = add_task_ioctl(HIGH, 1000, bad_res, 1);
    if (ret < 0 && errno == EINVAL)
        PASS("Rejected invalid resource ID %d (EINVAL)", IOCTL_NUM_RESOURCES);
    else
        FAIL("Expected EINVAL for resource ID %d (got %ld)", IOCTL_NUM_RESOURCES, ret);

    printf("\n");
}

/* ================================================================== */
/*  Test 3 — Concurrent access (parent + child)                        */
/* ================================================================== */
static void test_concurrent_access(void)
{
    printf("=== Test 3: Concurrent Access ===\n");

    pid_t pid = fork();
    if (pid == 0) {
        /* Child: open its own file descriptor */
        int child_fd = open(KSCHEDULER_DEVICE, O_RDWR);
        if (child_fd < 0) { perror("child open"); exit(1); }

        int res[] = {0};
        struct ioctl_add_task_args args = {
            .priority = HIGH, .duration = 1000,
            .resources = {0}, .resource_count = 1
        };
        if (ioctl(child_fd, IOCTL_ADD_TASK, &args) < 0) {
            fprintf(stderr, "Child FAIL: add_task (errno=%d)\n", errno);
            close(child_fd);
            exit(1);
        }
        printf("  PASS: Child added HIGH task (ID=%d)\n", args.result);
        (void)res;
        close(child_fd);
        exit(0);
    } else if (pid > 0) {
        int res[] = {1};
        long ret = add_task_ioctl(MEDIUM, 1500, res, 1);
        if (ret > 0) PASS("Parent added MEDIUM task (ID=%ld)", ret);
        else         FAIL("Parent failed (errno=%d)", errno);
        wait(NULL);
    } else {
        perror("fork");
    }
    printf("\n");
}

/* ================================================================== */
/*  Test 4 — Deadlock scenario                                         */
/* ================================================================== */
static void test_deadlock_scenario(void)
{
    printf("=== Test 4: Deadlock Detection ===\n");

    int res_a[] = {0};
    int res_b[] = {1};

    long t1 = add_task_ioctl(HIGH, 2000, res_a, 1);
    long t2 = add_task_ioctl(HIGH, 2000, res_b, 1);

    if (t1 < 0 || t2 < 0) {
        FAIL("Could not set up deadlock tasks");
        return;
    }
    printf("  INFO: Tasks %ld (needs A) and %ld (needs B) created\n", t1, t2);

    /* Force a deadlock: acquire A here; task t1 can't run */
    if (acquire_resources_ioctl(res_a, 1) != 0) {
        FAIL("Could not acquire A to set up deadlock");
        return;
    }
    if (acquire_resources_ioctl(res_b, 1) != 0) {
        FAIL("Could not acquire B to set up deadlock");
        release_resources_ioctl(res_a, 1);
        return;
    }
    printf("  INFO: Holding A and B — tasks %ld and %ld are mutually blocked\n",
           t1, t2);

    long ret = schedule_ioctl();
    if (ret == 0) PASS("Scheduler active (check dmesg for deadlock resolution)");
    else          FAIL("Scheduler failed (errno=%d)", errno);

    release_resources_ioctl(res_a, 1);
    release_resources_ioctl(res_b, 1);
    printf("\n");
}

/* ================================================================== */
/*  Test 5 — Resource exhaustion                                       */
/* ================================================================== */
static void test_resource_exhaustion(void)
{
    printf("=== Test 5: Resource Exhaustion ===\n");

    int res_a[] = {0};   /* Resource A has 2 instances */

    /* First two acquires should succeed */
    if (acquire_resources_ioctl(res_a, 1) == 0)
        PASS("Acquired A (1/2)");
    else
        FAIL("Failed first acquire of A (errno=%d)", errno);

    if (acquire_resources_ioctl(res_a, 1) == 0)
        PASS("Acquired A (2/2)");
    else
        FAIL("Failed second acquire of A (errno=%d)", errno);

    /* Third acquire must fail with EAGAIN */
    errno = 0;
    if (acquire_resources_ioctl(res_a, 1) < 0 && errno == EAGAIN)
        PASS("Correctly rejected third acquire (EAGAIN — exhausted)");
    else
        FAIL("Expected EAGAIN on third acquire (errno=%d)", errno);

    release_resources_ioctl(res_a, 1);
    release_resources_ioctl(res_a, 1);
    printf("\n");
}

/* ================================================================== */
/*  Test 6 — Priority execution order                                  */
/* ================================================================== */
static void test_priority_execution(void)
{
    printf("=== Test 6: Priority Execution Order ===\n");

    int res[] = {0};
    add_task_ioctl(LOW,    1000, res, 1);
    add_task_ioctl(HIGH,   1000, res, 1);
    add_task_ioctl(MEDIUM, 1000, res, 1);

    long ret = schedule_ioctl();
    if (ret == 0) {
        PASS("Scheduler started — check dmesg for execution order");
        printf("  INFO: Expected order: HIGH → MEDIUM → LOW\n");
    } else {
        FAIL("Scheduler failed (errno=%d)", errno);
    }
    printf("\n");
}

/* ================================================================== */
/*  Test 7 — Runtime resource reconfiguration (Fix 3)                 */
/* ================================================================== */
static void test_set_resource_count(void)
{
    printf("=== Test 7: Runtime Resource Reconfiguration ===\n");

    int res_c[] = {2};   /* Resource C starts at 1 instance */

    /* Should fail on second acquire (only 1 instance) */
    if (acquire_resources_ioctl(res_c, 1) == 0) {
        PASS("Acquired C (1/1)");
    } else {
        FAIL("Unexpected failure acquiring C");
        return;
    }

    errno = 0;
    if (acquire_resources_ioctl(res_c, 1) < 0 && errno == EAGAIN)
        PASS("Correctly rejected second C acquire (EAGAIN)");
    else
        FAIL("Expected EAGAIN on second acquire");

    /* Expand Resource C to 2 instances at runtime */
    long ret = set_resource_count_ioctl(2, 2);
    if (ret == 0)
        PASS("Resource C capacity expanded to 2 at runtime");
    else
        FAIL("set_resource_count failed (errno=%d)", errno);

    /* Now second acquire should succeed */
    if (acquire_resources_ioctl(res_c, 1) == 0)
        PASS("Second C acquire succeeded after reconfiguration");
    else
        FAIL("Second C acquire still failing after reconfiguration (errno=%d)", errno);

    /* Cleanup */
    release_resources_ioctl(res_c, 1);
    release_resources_ioctl(res_c, 1);
    /* Restore original capacity */
    set_resource_count_ioctl(2, 1);
    printf("\n");
}

/* ================================================================== */
/*  main                                                               */
/* ================================================================== */
int main(void)
{
    printf("Kernel-Space Scheduler Tests\n");
    printf("============================\n");
    printf("Device: %s\n\n", KSCHEDULER_DEVICE);

    if (setup_device() < 0)
        return 1;

    test_system_calls();
    test_invalid_inputs();
    test_concurrent_access();
    test_deadlock_scenario();
    test_resource_exhaustion();
    test_priority_execution();
    test_set_resource_count();

    teardown_device();
    printf("All kernel-space tests completed.\n");
    return 0;
}
