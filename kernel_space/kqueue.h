#ifndef _KQUEUE_H
#define _KQUEUE_H

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/cdev.h>
#include <linux/workqueue.h>

/* Shared ioctl interface (structs + command numbers) */
#include "kqueue_ioctl.h"

#define NUM_RESOURCES          3
#define MAX_RESOURCE_INSTANCES 5
#define MAX_WAITING_TASKS      64

/* Resource IDs */
enum {
    RESOURCE_A = 0,
    RESOURCE_B = 1,
    RESOURCE_C = 2
};

/* Priority levels */
typedef enum {
    PRIORITY_HIGH = 0,
    PRIORITY_MEDIUM = 1,
    PRIORITY_LOW = 2,
    PRIORITY_COUNT
} priority_t;

/* Task states */
typedef enum {
    TASK_QUEUED,
    TASK_RUNNING,
    TASK_COMPLETED,
    TASK_ABORTED
} task_state_t;

/* Task structure */
typedef struct kernel_task {
    int id;
    priority_t priority;
    task_state_t state;
    int duration; /* ms */
    int resource_count;
    int *resources;
    ktime_t enqueue_time;
    struct list_head list;
    struct work_struct work;  /* Asynchronous workqueue execution */
} kernel_task_t;

/* Resource tracking: bounded by maximum instances to prevent PID buffer overflows */
typedef struct {
    int count;                                   /* currently available instances */
    int max_count;                               /* maximum (configurable at runtime) */
    int holders[MAX_RESOURCE_INSTANCES];         /* IDs/PIDs holding each instance (0 = free) */
} resource_info_t;

/* Resource manager */
typedef struct {
    spinlock_t lock;
    resource_info_t info[NUM_RESOURCES];
    wait_queue_head_t waitq[NUM_RESOURCES];
} kernel_resource_manager_t;

/* Scheduler */
typedef struct {
    struct list_head queues[PRIORITY_COUNT];
    struct list_head waiting_queue;
    struct mutex lock;
    wait_queue_head_t task_waitq;
    struct task_struct *scheduler_thread;
    bool stop_scheduler;
    unsigned long aging_threshold_ms;
} kernel_scheduler_t;

/* ------------------------------------------------------------------ */
/*  System call declarations                                          */
/* ------------------------------------------------------------------ */
asmlinkage long sys_add_task(int priority, int duration,
                             const int __user *resources,
                             int resource_count);
asmlinkage long sys_schedule_tasks(void);
asmlinkage long sys_acquire_resources(const int __user *resources,
                                      int resource_count);
asmlinkage long sys_release_resources(const int __user *resources,
                                      int resource_count);

/* ------------------------------------------------------------------ */
/*  Internal API                                                      */
/* ------------------------------------------------------------------ */
int  kqueue_init_scheduler(void);
void kqueue_cleanup_scheduler(void);
int  add_task_to_queue(int priority, int duration,
                       const int *resources, int resource_count);
int  acquire_resources(const int *resources, int resource_count, int task_id);
void release_resources(const int *resources, int resource_count, int task_id);

/**
 * kqueue_set_resource_count - change a resource's capacity at runtime
 * @resource_id: 0=A, 1=B, 2=C
 * @new_count:   new maximum (>= 1, <= MAX_RESOURCE_INSTANCES)
 *
 * Returns 0 on success, -EINVAL for bad arguments.
 */
int kqueue_set_resource_count(int resource_id, int new_count);

#endif /* _KQUEUE_H */
