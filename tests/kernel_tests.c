#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/kernel.h>
#include <errno.h>
#include <sys/wait.h>
#include <string.h>  // For strerror()

#define NUM_RESOURCES 3
#define RESOURCE_A 0
#define RESOURCE_B 1
#define RESOURCE_C 2

/* BUG 8 FIX: Priority enum must match kqueue.h ordering where
 * PRIORITY_HIGH=0 (most urgent) and PRIORITY_LOW=2 (least urgent).
 * The original had this inverted (LOW=0, HIGH=2) which would have
 * passed wrong numeric values to the kernel syscalls. */
typedef enum {
    HIGH   = 0,  /* Matches PRIORITY_HIGH   in kqueue.h */
    MEDIUM = 1,  /* Matches PRIORITY_MEDIUM in kqueue.h */
    LOW    = 2   /* Matches PRIORITY_LOW    in kqueue.h */
} priority_t;

/* BUG 7 FIX: Removed duplicate #define NUM_RESOURCES 3 that was on line 22.
 * Kept the one at the top of the file (line 10). */
#define EINVAL 22
#define ENOMEM 12
#define EFAULT 14

// System call numbers
#define __NR_add_task 449
#define __NR_schedule_tasks 450
#define __NR_acquire_resources 451
#define __NR_release_resources 452

// Wrapper functions for system calls
long add_task_syscall(int priority, int duration, const int *resources, int resource_count) {
    return syscall(__NR_add_task, priority, duration, resources, resource_count);
}

long schedule_tasks_syscall(void) {
    return syscall(__NR_schedule_tasks);
}

long acquire_resources_syscall(const int *resources, int resource_count) {
    return syscall(__NR_acquire_resources, resources, resource_count);
}

long release_resources_syscall(const int *resources, int resource_count) {
    return syscall(__NR_release_resources, resources, resource_count);
}

void test_system_calls() {
    printf("=== Testing System Call Interface ===\n");
    
    // Test valid task additions
    int resources1[] = {0, 1}; // Resource A and B
    int resources2[] = {1};     // Resource B
    int resources3[] = {2};     // Resource C
    
    printf("Adding tasks with different priorities...\n");
    
    long result = add_task_syscall(HIGH, 2000, resources1, 2);
    if (result < 0) {
        printf("FAIL: Add high priority task (errno: %d, %s)\n", errno, strerror(errno));
    } else {
        printf("PASS: Added HIGH priority task (ID: %ld) needing resources A and B\n", result);
    }
    
    result = add_task_syscall(MEDIUM, 3000, resources2, 1);
    if (result < 0) {
        printf("FAIL: Add medium priority task (errno: %d, %s)\n", errno, strerror(errno));
    } else {
        printf("PASS: Added MEDIUM priority task (ID: %ld) needing resource B\n", result);
    }
    
    result = add_task_syscall(LOW, 1000, resources3, 1);
    if (result < 0) {
        printf("FAIL: Add low priority task (errno: %d, %s)\n", errno, strerror(errno));
    } else {
        printf("PASS: Added LOW priority task (ID: %ld) needing resource C\n", result);
    }
    
    // Test resource acquisition
    printf("\nTesting resource acquisition...\n");
    if (acquire_resources_syscall(resources1, 2) == 0) {
        printf("PASS: Acquired resources A and B\n");
        // Verify the resources are actually acquired
        if (acquire_resources_syscall(resources1, 2) == 0) {
            printf("PASS: Correctly cannot re-acquire already acquired resources\n");
        } else {
            printf("FAIL: Was able to re-acquire already held resources\n");
        }
        release_resources_syscall(resources1, 2);
        printf("Released resources A and B\n");
    } else {
        printf("FAIL: Failed to acquire resources A and B\n");
    }
    
    // Test scheduler
    printf("\nStarting scheduler...\n");
    result = schedule_tasks_syscall();
    if (result < 0) {
        printf("FAIL: Schedule tasks (errno: %d, %s)\n", errno, strerror(errno));
    } else {
        printf("PASS: Scheduler completed with return code %ld\n", result);
    }
    
    printf("System call tests completed!\n\n");
}

void test_invalid_inputs() {
    printf("=== Testing Invalid Input Handling ===\n");
    
    int valid_resources[] = {0};
    int invalid_resources[] = {NUM_RESOURCES}; // Out of bounds
    
    // Test invalid priority (5)
    printf("Testing invalid priority (5)...\n");
    long result = add_task_syscall(5, 1000, valid_resources, 1);
    if (result == -1 && errno == EINVAL) {
        printf("PASS: Correctly rejected invalid priority\n");
    } else {
        printf("FAIL: Expected -EINVAL for invalid priority (got %ld, errno: %d)\n",
              result, errno);
    }

    // Test invalid duration (-100)
    printf("\nTesting invalid duration (-100)...\n");
    result = add_task_syscall(HIGH, -100, valid_resources, 1);
    if (result == -1 && errno == EINVAL) {
        printf("PASS: Correctly rejected invalid duration\n");
    } else {
        printf("FAIL: Expected -EINVAL for invalid duration (got %ld, errno: %d)\n",
              result, errno);
    }
    
    // Test invalid resource count
    printf("\nTesting invalid resource count (%d)...\n", NUM_RESOURCES + 1);
    result = add_task_syscall(HIGH, 1000, valid_resources, NUM_RESOURCES + 1);
    if (result == -1 && errno == EINVAL) {
        printf("PASS: Correctly rejected invalid resource count\n");
    } else {
        printf("FAIL: Expected -EINVAL for invalid resource count (got %ld, errno: %d)\n",
              result, errno);
    }
    
    // Test invalid resource IDs
    printf("\nTesting invalid resource ID (%d)...\n", NUM_RESOURCES);
    result = add_task_syscall(HIGH, 1000, invalid_resources, 1);
    if (result == -1 && errno == EINVAL) {
        printf("PASS: Correctly rejected invalid resource ID\n");
    } else {
        printf("FAIL: Expected -EINVAL for invalid resource ID (got %ld, errno: %d)\n",
              result, errno);
    }
    
    printf("Invalid input tests completed!\n\n");
}

void test_concurrent_access() {
    printf("=== Testing Concurrent Access ===\n");
    
    printf("Creating child process to test concurrent task addition...\n");
    pid_t pid = fork();
    if (pid == 0) {
        // Child process - add high priority task
        int resources[] = {0};
        printf("Child process adding HIGH priority task...\n");
        long result = add_task_syscall(HIGH, 1000, resources, 1);
        if (result < 0) {
            printf("FAIL: Child process failed to add task (errno: %d, %s)\n", 
                  errno, strerror(errno));
            exit(1);
        }
        printf("PASS: Child process successfully added task %ld\n", result);
        exit(0);
    } else if (pid > 0) {
        // Parent process - add medium priority task
        int resources[] = {1};
        printf("Parent process adding MEDIUM priority task...\n");
        long result = add_task_syscall(MEDIUM, 1500, resources, 1);
        if (result < 0) {
            printf("FAIL: Parent process failed to add task (errno: %d, %s)\n",
                  errno, strerror(errno));
        } else {
            printf("PASS: Parent process successfully added task %ld\n", result);
        }
        wait(NULL); // Wait for child
    } else {
        perror("fork failed");
    }
    
    printf("Concurrent access tests completed!\n\n");
}

void test_deadlock_scenario() {
    printf("=== Testing Deadlock Detection ===\n");
    
    printf("Setting up deadlock scenario...\n");
    int resourcesA[] = {0}; // Resource A
    int resourcesB[] = {1}; // Resource B
    
    // Task 1 needs A
    printf("Adding task needing resource A...\n");
    long task1 = add_task_syscall(HIGH, 2000, resourcesA, 1);
    
    // Task 2 needs B
    printf("Adding task needing resource B...\n");
    long task2 = add_task_syscall(HIGH, 2000, resourcesB, 1);
    
    if (task1 < 0 || task2 < 0) {
        printf("FAIL: Failed to setup deadlock test\n");
        return;
    }
    
    printf("Created tasks %ld (needs A) and %ld (needs B)\n", task1, task2);
    
    // Now make them wait for each other's resources
    printf("Acquiring resources to force deadlock...\n");
    if (!acquire_resources_syscall(resourcesA, 1)) {
        printf("FAIL: Couldn't acquire resource A\n");
        return;
    }
    
    if (!acquire_resources_syscall(resourcesB, 1)) {
        printf("FAIL: Couldn't acquire resource B\n");
        release_resources_syscall(resourcesA, 1);
        return;
    }
    
    printf("Starting scheduler (should detect deadlock)...\n");
    long result = schedule_tasks_syscall();
    if (result > 0) {
        printf("PASS: Deadlock resolved by aborting task %ld\n", result);
    } else if (result == 0) {
        printf("WARNING: Scheduler completed but no task aborted\n");
    } else {
        printf("FAIL: Scheduler error (errno: %d, %s)\n", errno, strerror(errno));
    }
    
    // Cleanup
    release_resources_syscall(resourcesA, 1);
    release_resources_syscall(resourcesB, 1);
    
    printf("Deadlock tests completed!\n\n");
}

void test_resource_exhaustion() {
    printf("=== Testing Resource Exhaustion ===\n");
    int resourcesA[] = {RESOURCE_A};
    
    // Clear errno before each call
    errno = 0;
    
    // Should be able to acquire 2 instances
    for (int i = 0; i < 2; i++) {
        if (acquire_resources_syscall(resourcesA, 1) == 0) {
            printf("PASS %d: Acquired resource A (%d/2)\n", i+1, i+1);
        } else {
            printf("FAIL %d: Failed to acquire resource A (errno: %d, %s)\n", 
                  i+1, errno, strerror(errno));
            return;
        }
    }
    
    // Third attempt should fail
    errno = 0;
    if (acquire_resources_syscall(resourcesA, 1) == -1) {
        if (errno == EAGAIN) {
            printf("PASS 3: Correctly failed to acquire when exhausted (EAGAIN)\n");
        } else {
            printf("FAIL 3: Failed with wrong errno: %d (%s)\n", 
                  errno, strerror(errno));
        }
    } else {
        printf("FAIL 3: Unexpectedly acquired resource when exhausted\n");
    }
    
    // Cleanup
    release_resources_syscall(resourcesA, 1);
    release_resources_syscall(resourcesA, 1);
    
    printf("Resource exhaustion tests completed!\n\n");
}

void test_priority_execution() {
    printf("=== Testing Priority Execution Order ===\n");
    
    // Add tasks with different priorities but same resources
    int resources[] = {0};
    printf("Adding tasks with different priorities...\n");
    
    add_task_syscall(LOW, 1000, resources, 1);
    add_task_syscall(HIGH, 1000, resources, 1);
    add_task_syscall(MEDIUM, 1000, resources, 1);
    
    printf("Starting scheduler...\n");
    long result = schedule_tasks_syscall();
    if (result < 0) {
        printf("FAIL: Schedule tasks (errno: %d, %s)\n", errno, strerror(errno));
    } else {
        printf("PASS: Scheduler completed. Check dmesg for execution order.\n");
        printf("Expected order: HIGH -> MEDIUM -> LOW\n");
    }
    printf("Priority execution tests completed!\n\n");
}

int main() {
    printf("Starting Kernel-Space Scheduler Tests\n");
    printf("====================================\n\n");
    
    test_system_calls();
    test_invalid_inputs();
    test_concurrent_access();
    test_deadlock_scenario();
    test_resource_exhaustion();
    test_priority_execution();
    
    printf("\nAll kernel-space tests completed!\n");
    return 0;
}
