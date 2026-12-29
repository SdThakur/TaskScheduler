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
#include <limits.h>
#include <signal.h>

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
#define FAIL(fmt, ...) \
    do { failures++; printf("  FAIL: " fmt "\n", ##__VA_ARGS__); } while (0)

static int failures = 0;   /* main() exits non-zero if any check failed */

/* Acquire, retrying for up to 15 s while tasks from earlier tests finish */
static long acquire_when_free(const int *resources, int resource_count)
{
    long ret = -EAGAIN;
    for (int i = 0; i < 1500 && ret == -EAGAIN; i++) {
        ret = acquire_resources_ioctl(resources, resource_count);
        if (ret == -EAGAIN) usleep(10000);
    }
    return ret;
}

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
    if (acquire_when_free(res_ab, 2) == 0) {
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

    /* Acquire and release must reject lengths that do not fit the array */
    int bad_counts[] = {0, -1, IOCTL_NUM_RESOURCES + 1, INT_MAX};
    for (int i = 0; i < 4; i++) {
        long acq = acquire_resources_ioctl(valid_res, bad_counts[i]);
        long rel = release_resources_ioctl(valid_res, bad_counts[i]);
        if (acq == -EINVAL && rel == -EINVAL)
            PASS("Acquire/release rejected resource_count=%d (EINVAL)", bad_counts[i]);
        else
            FAIL("Expected EINVAL for resource_count=%d (acquire %ld, release %ld)",
                 bad_counts[i], acq, rel);
    }

    printf("\n");
}

/* ================================================================== */
/*  Test 3 — Concurrent access (parent + child)                        */
/* ================================================================== */
static void test_concurrent_access(void)
{
    printf("=== Test 3: Concurrent Access ===\n");

    fflush(stdout);   /* so the child does not print buffered output again */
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
        int status = 0;
        wait(&status);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            FAIL("Child process failed");
    } else {
        perror("fork");
    }
    printf("\n");
}

/* ================================================================== */
/*  Test 4 — Tasks competing with a process for A and B                */
/* ================================================================== */
static void test_resource_contention(void)
{
    printf("=== Test 4: Contention for A and B ===\n");

    int res_a[] = {0};
    int res_b[] = {1};

    long t1 = add_task_ioctl(HIGH, 2000, res_a, 1);
    long t2 = add_task_ioctl(HIGH, 2000, res_b, 1);

    if (t1 < 0 || t2 < 0) {
        FAIL("Could not add the competing tasks");
        return;
    }
    printf("  INFO: Tasks %ld (needs A) and %ld (needs B) created\n", t1, t2);

    /* Hold one A and one B here while the tasks compete for the rest */
    if (acquire_when_free(res_a, 1) != 0) {
        FAIL("Could not acquire A alongside the tasks");
        return;
    }
    if (acquire_when_free(res_b, 1) != 0) {
        FAIL("Could not acquire B alongside the tasks");
        release_resources_ioctl(res_a, 1);
        return;
    }
    printf("  INFO: Holding A and B — tasks %ld and %ld use what is left\n",
           t1, t2);

    long ret = schedule_ioctl();
    if (ret == 0) PASS("Scheduler still active while A and B are held");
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
    if (acquire_when_free(res_a, 1) == 0)
        PASS("Acquired A (1/2)");
    else
        FAIL("Failed first acquire of A (errno=%d)", errno);

    if (acquire_when_free(res_a, 1) == 0)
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

    /* The kernel log shows the order in which the scheduler starts tasks */
    int log_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
    if (log_fd < 0) {
        FAIL("Cannot read /dev/kmsg (errno=%d); run as root", errno);
        return;
    }
    lseek(log_fd, 0, SEEK_END);

    /* One instance of A, held here, so the tasks queue up and run one by one */
    if (set_resource_count_ioctl(0, 1) != 0 || acquire_when_free(res, 1) != 0) {
        FAIL("Could not hold A to set up the queue");
        set_resource_count_ioctl(0, 2);
        close(log_fd);
        return;
    }

    long low    = add_task_ioctl(LOW,    100, res, 1);
    long high   = add_task_ioctl(HIGH,   100, res, 1);
    long medium = add_task_ioctl(MEDIUM, 100, res, 1);
    usleep(200000);   /* let the scheduler see all three before A is free */
    release_resources_ioctl(res, 1);

    /* Collect the start order of our three tasks. Longer tasks left over from
     * earlier tests may use A first, so allow up to 15 s. */
    long order[3] = {0};
    int started = 0;
    for (int i = 0; i < 1500 && started < 3; i++) {
        char line[1024];
        ssize_t len;
        while (started < 3 && (len = read(log_fd, line, sizeof(line) - 1)) > 0) {
            line[len] = '\0';
            char *msg = strstr(line, "Executing task ");
            long id = msg ? atol(msg + strlen("Executing task ")) : 0;
            if (id > 0 && (id == low || id == high || id == medium))
                order[started++] = id;
        }
        usleep(10000);
    }
    close(log_fd);

    if (started == 3 && order[0] == high && order[1] == medium && order[2] == low)
        PASS("Ran HIGH → MEDIUM → LOW although LOW was added first");
    else
        FAIL("Wrong order: %ld, %ld, %ld (expected %ld, %ld, %ld)",
             order[0], order[1], order[2], high, medium, low);

    /* Restore original capacity once A is free again */
    if (acquire_when_free(res, 1) == 0)
        release_resources_ioctl(res, 1);
    set_resource_count_ioctl(0, 2);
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
    if (acquire_when_free(res_c, 1) == 0) {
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

    /* One request for C twice needs two instances, so it must fail as well */
    int res_cc[] = {2, 2};
    release_resources_ioctl(res_c, 1);
    if (acquire_resources_ioctl(res_cc, 2) == -EAGAIN)
        PASS("Correctly rejected a request for C twice (EAGAIN)");
    else
        FAIL("Expected EAGAIN when requesting C twice with one instance");
    if (acquire_when_free(res_c, 1) != 0)
        FAIL("C was not left free after the rejected request");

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

    /* Shrink back to 1 while both are held: C is free only after both releases */
    set_resource_count_ioctl(2, 1);
    release_resources_ioctl(res_c, 1);
    long after_one = acquire_resources_ioctl(res_c, 1);
    release_resources_ioctl(res_c, 1);
    long after_both = acquire_resources_ioctl(res_c, 1);
    if (after_one == -EAGAIN && after_both == 0)
        PASS("Shrinking C while in use kept the count correct");
    else
        FAIL("Wrong count after shrinking C (acquire returned %ld, then %ld)",
             after_one, after_both);
    release_resources_ioctl(res_c, 1);
    printf("\n");
}

/* ================================================================== */
/*  Test 8 — Resources are released when their holder goes away        */
/* ================================================================== */
static void test_release_on_exit(void)
{
    printf("=== Test 8: Release on Exit ===\n");

    int res_a[] = {0};
    int res_c[] = {2};   /* Resource C has 1 instance */
    int ready[2];

    /* The parent holds A throughout; the child must not affect it */
    if (acquire_when_free(res_a, 1) != 0 || pipe(ready) != 0) {
        FAIL("Could not set up the test");
        return;
    }

    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        FAIL("fork failed (errno=%d)", errno);
        release_resources_ioctl(res_a, 1);
        return;
    }
    if (pid == 0) {
        /* Child: take C through its own handle, then hang without releasing */
        struct ioctl_resource_args args = { .resources = {2}, .resource_count = 1 };
        int child_fd = open(KSCHEDULER_DEVICE, O_RDWR);
        char ok = child_fd >= 0 && ioctl(child_fd, IOCTL_ACQUIRE_RES, &args) == 0;
        if (write(ready[1], &ok, 1) != 1) _exit(1);
        for (;;) pause();
    }

    char ok = 0;
    if (read(ready[0], &ok, 1) != 1 || !ok)
        FAIL("Child could not acquire C");
    if (acquire_resources_ioctl(res_c, 1) == -EAGAIN)
        PASS("C is taken while the child holds it");
    else
        FAIL("C should be taken while the child holds it");

    /* Releasing through this handle must not free what the child holds */
    release_resources_ioctl(res_c, 1);
    if (acquire_resources_ioctl(res_c, 1) == -EAGAIN)
        PASS("Another handle cannot release the child's C");
    else
        FAIL("Another handle released the child's C");

    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    close(ready[0]);
    close(ready[1]);

    if (acquire_resources_ioctl(res_c, 1) == 0) {
        PASS("C was released when the child was killed");
        release_resources_ioctl(res_c, 1);
    } else {
        FAIL("C is still taken after the child was killed");
    }

    /* The child also had a copy of our handle; its exit must not free our A */
    set_resource_count_ioctl(0, 1);
    if (acquire_resources_ioctl(res_a, 1) == -EAGAIN)
        PASS("The parent still holds A");
    else
        FAIL("The parent lost A when the child exited");
    release_resources_ioctl(res_a, 1);
    set_resource_count_ioctl(0, 2);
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
    test_resource_contention();
    test_resource_exhaustion();
    test_priority_execution();
    test_set_resource_count();
    test_release_on_exit();

    teardown_device();
    if (failures) {
        printf("%d kernel-space check(s) FAILED.\n", failures);
        return 1;
    }
    printf("All kernel-space tests passed.\n");
    return 0;
}
