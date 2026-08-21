#include "kqueue.h"
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/cdev.h>

/* Global scheduler and resource manager instances */
static kernel_scheduler_t         scheduler;
static kernel_resource_manager_t  resource_mgr;

/* ------------------------------------------------------------------ */
/*  Character device state                                              */
/* ------------------------------------------------------------------ */
static int            kqueue_major;
static struct class  *kqueue_class;
static struct cdev    kqueue_cdev;

/* ================================================================== */
/*  Resource manager initialisation                                    */
/* ================================================================== */
static void init_resource_manager(void)
{
    int i;
    spin_lock_init(&resource_mgr.lock);

    for (i = 0; i < NUM_RESOURCES; i++) {
        init_waitqueue_head(&resource_mgr.waitq[i]);
        resource_mgr.info[i].max_count =
            (i == RESOURCE_A) ? 2 :
            (i == RESOURCE_B) ? 3 : 1;
        resource_mgr.info[i].count = resource_mgr.info[i].max_count;
        memset(resource_mgr.info[i].holders, 0,
               sizeof(resource_mgr.info[i].holders));
    }
}

/* ================================================================== */
/*  Runtime resource reconfiguration (Fix 3)                          */
/* ================================================================== */

/**
 * kqueue_set_resource_count - change a resource's capacity at runtime.
 *
 * Adjusts max_count and the available count by the same delta while
 * holding the spinlock so no race can occur with acquire/release.
 */
int kqueue_set_resource_count(int resource_id, int new_count)
{
    unsigned long flags;
    int old_max, delta;

    if (resource_id < 0 || resource_id >= NUM_RESOURCES || new_count < 1) {
        pr_err("kqueue_set_resource_count: invalid args (id=%d count=%d)\n",
               resource_id, new_count);
        return -EINVAL;
    }

    spin_lock_irqsave(&resource_mgr.lock, flags);

    old_max = resource_mgr.info[resource_id].max_count;
    delta   = new_count - old_max;

    resource_mgr.info[resource_id].max_count  = new_count;
    resource_mgr.info[resource_id].count     += delta;

    /* Clamp available count to valid range [0, new_count] */
    if (resource_mgr.info[resource_id].count > new_count)
        resource_mgr.info[resource_id].count = new_count;
    if (resource_mgr.info[resource_id].count < 0)
        resource_mgr.info[resource_id].count = 0;

    spin_unlock_irqrestore(&resource_mgr.lock, flags);

    pr_info("Resource %d capacity: %d → %d\n", resource_id, old_max, new_count);
    wake_up(&scheduler.task_waitq);   /* unblock any newly-satisfiable tasks */
    return 0;
}

/* ================================================================== */
/*  Aging check — caller MUST hold scheduler.lock                      */
/* ================================================================== */
static void check_aging(struct list_head *queue)
{
    kernel_task_t *task, *tmp;
    ktime_t now = ktime_get();

    /* Caller already holds scheduler.lock — do NOT re-lock here */
    list_for_each_entry_safe(task, tmp, queue, list) {
        if (ktime_ms_delta(now, task->enqueue_time) > scheduler.aging_threshold_ms) {
            if (task->priority > PRIORITY_HIGH) {
                task->priority--;
                pr_info("Task %d priority boosted to %d\n",
                        task->id, task->priority);
                /* Physically move to the correct priority queue */
                list_del(&task->list);
                list_add_tail(&task->list,
                              &scheduler.queues[task->priority]);
                task->enqueue_time = now;   /* reset aging clock */
            }
        }
    }
}

/* ================================================================== */
/*  Deadlock detection — wait-for graph cycle detection (Fix 4)        */
/* ================================================================== */

/*
 * detect_deadlock — returns 1 only if there is a confirmed circular wait
 * among tasks in the waiting queue.
 *
 * Algorithm
 * ---------
 * 1. Snapshot the waiting queue to obtain task IDs (nodes).
 * 2. For each waiting task T_i:
 *      For each resource R that T_i needs and that is fully exhausted:
 *        For each task T_j (from holders[]) that is ALSO waiting:
 *          Add directed edge T_i → T_j ("T_i waits for T_j").
 * 3. If every waiting task has at least one such edge to another waiter,
 *    a circular dependency is confirmed.
 *
 * Caller holds scheduler.lock; we additionally acquire resource_mgr spinlock.
 */
static int detect_deadlock(void)
{
    unsigned long flags;
    kernel_task_t *task;
    int waiting_ids[MAX_TASKS];
    int n = 0;
    int cycle_count = 0;

    spin_lock_irqsave(&resource_mgr.lock, flags);

    /* --- 1. Collect waiting task IDs -------------------------------- */
    list_for_each_entry(task, &scheduler.waiting_queue, list) {
        if (n < MAX_TASKS)
            waiting_ids[n++] = task->id;
    }

    if (n == 0) {
        spin_unlock_irqrestore(&resource_mgr.lock, flags);
        return 0;
    }

    /* --- 2. Check for circular wait --------------------------------- */
    list_for_each_entry(task, &scheduler.waiting_queue, list) {
        int blocked_by_waiter = 0;

        for (int r = 0; r < task->resource_count && !blocked_by_waiter; r++) {
            int res = task->resources[r];
            if (res < 0 || res >= NUM_RESOURCES) continue;
            if (resource_mgr.info[res].count > 0) continue;  /* still available */

            /*
             * Resource is exhausted.  Check if any holder is also in the
             * waiting queue — that would form a cycle edge.
             */
            for (int j = 0; j < MAX_TASKS && !blocked_by_waiter; j++) {
                if (!resource_mgr.info[res].holders[j]) continue;
                for (int k = 0; k < n; k++) {
                    if (waiting_ids[k] == j) {
                        blocked_by_waiter = 1;
                        break;
                    }
                }
            }
        }

        if (blocked_by_waiter)
            cycle_count++;
    }

    spin_unlock_irqrestore(&resource_mgr.lock, flags);

    /* --- 3. Deadlock confirmed only when ALL waiters form a cycle ---- */
    return (n > 0 && cycle_count == n);
}

/* ================================================================== */
/*  Task execution helpers                                             */
/* ================================================================== */

/* Release all resources held by task */
static void execute_task(kernel_task_t *task)
{
    task->state = TASK_RUNNING;
    pr_info("Executing task %d (priority: %d)\n", task->id, task->priority);

    msleep(task->duration);

    release_resources(task->resources, task->resource_count, task->id);
    task->state = TASK_COMPLETED;
    kfree(task->resources);
    kfree(task);
}

/*
 * try_acquire_and_run — attempt to acquire all resources for @task and
 * run it.  Caller holds scheduler.lock; this function does NOT release it.
 * Returns 1 on success (task has been dispatched), 0 on resource failure.
 */
static int try_acquire_and_run(kernel_task_t *task)
{
    if (acquire_resources(task->resources, task->resource_count, task->id) == 0) {
        list_del(&task->list);
        execute_task(task);
        return 1;
    }
    return 0;
}

/* Returns 1 if task_id holds any resource */
static int task_holds_resources(int task_id)
{
    int i;
    for (i = 0; i < NUM_RESOURCES; i++) {
        if (resource_mgr.info[i].holders[task_id])
            return 1;
    }
    return 0;
}

/* ================================================================== */
/*  Scheduler kthread                                                  */
/* ================================================================== */
static int scheduler_thread_func(void *data)
{
    while (!kthread_should_stop()) {
        mutex_lock(&scheduler.lock);

        /* Age tasks in all queues (lock already held) */
        for (int i = 0; i < PRIORITY_COUNT; i++)
            check_aging(&scheduler.queues[i]);
        check_aging(&scheduler.waiting_queue);

        /* Resolve deadlock if detected */
        if (detect_deadlock()) {
            if (!list_empty(&scheduler.waiting_queue)) {
                kernel_task_t *task =
                    list_first_entry(&scheduler.waiting_queue,
                                     kernel_task_t, list);
                list_del(&task->list);
                pr_warn("Deadlock resolved: aborting task %d\n", task->id);
                task->state = TASK_ABORTED;
                kfree(task->resources);
                kfree(task);
            }
        }

        /* Dispatch tasks in priority order */
        for (int i = 0; i < PRIORITY_COUNT; i++) {
            if (!list_empty(&scheduler.queues[i])) {
                kernel_task_t *task =
                    list_first_entry(&scheduler.queues[i],
                                     kernel_task_t, list);
                if (!try_acquire_and_run(task))
                    list_move_tail(&task->list, &scheduler.waiting_queue);
            }
        }

        mutex_unlock(&scheduler.lock);
        msleep(10);  /* avoid busy-waiting */
    }
    return 0;
}

/* ================================================================== */
/*  Scheduler lifecycle                                                */
/* ================================================================== */
int kqueue_init_scheduler(void)
{
    int i;

    for (i = 0; i < PRIORITY_COUNT; i++)
        INIT_LIST_HEAD(&scheduler.queues[i]);
    INIT_LIST_HEAD(&scheduler.waiting_queue);

    mutex_init(&scheduler.lock);
    init_waitqueue_head(&scheduler.task_waitq);
    scheduler.aging_threshold_ms = 5000;
    scheduler.stop_scheduler     = false;

    init_resource_manager();

    scheduler.scheduler_thread =
        kthread_run(scheduler_thread_func, NULL, "kscheduler");
    if (IS_ERR(scheduler.scheduler_thread)) {
        pr_err("Failed to create scheduler thread\n");
        return PTR_ERR(scheduler.scheduler_thread);
    }

    pr_info("Kernel task scheduler initialized\n");
    return 0;
}

void kqueue_cleanup_scheduler(void)
{
    kernel_task_t *task, *tmp;
    int i;

    if (scheduler.scheduler_thread)
        kthread_stop(scheduler.scheduler_thread);

    mutex_lock(&scheduler.lock);

    for (i = 0; i < PRIORITY_COUNT; i++) {
        list_for_each_entry_safe(task, tmp, &scheduler.queues[i], list) {
            list_del(&task->list);
            kfree(task->resources);
            kfree(task);
        }
    }
    list_for_each_entry_safe(task, tmp, &scheduler.waiting_queue, list) {
        list_del(&task->list);
        kfree(task->resources);
        kfree(task);
    }

    mutex_unlock(&scheduler.lock);
    pr_info("Kernel task scheduler cleaned up\n");
}

/* ================================================================== */
/*  add_task_to_queue                                                  */
/* ================================================================== */
int add_task_to_queue(int priority, int duration,
                      const int *resources, int resource_count)
{
    static atomic_t task_id = ATOMIC_INIT(0);
    kernel_task_t *task;
    int i, ret = 0;

    if (priority < PRIORITY_HIGH || priority >= PRIORITY_COUNT) {
        pr_err("Invalid priority: %d\n", priority);
        return -EINVAL;
    }
    if (duration <= 0) {
        pr_err("Invalid duration: %d\n", duration);
        return -EINVAL;
    }
    if (resource_count <= 0 || resource_count > NUM_RESOURCES) {
        pr_err("Invalid resource_count: %d\n", resource_count);
        return -EINVAL;
    }
    if (!resources) {
        pr_err("NULL resources pointer\n");
        return -EINVAL;
    }

    task = kzalloc(sizeof(*task), GFP_KERNEL);
    if (!task) return -ENOMEM;

    task->resources = kmalloc_array(resource_count, sizeof(int), GFP_KERNEL);
    if (!task->resources) { ret = -ENOMEM; goto free_task; }

    for (i = 0; i < resource_count; i++) {
        if (resources[i] < 0 || resources[i] >= NUM_RESOURCES) {
            pr_err("Invalid resource ID: %d\n", resources[i]);
            ret = -EINVAL;
            goto free_resources;
        }
        task->resources[i] = resources[i];
    }

    task->id             = atomic_inc_return(&task_id);
    task->priority       = priority;
    task->duration       = duration;
    task->resource_count = resource_count;
    task->enqueue_time   = ktime_get();
    task->state          = TASK_QUEUED;
    INIT_LIST_HEAD(&task->list);

    mutex_lock(&scheduler.lock);
    list_add_tail(&task->list, &scheduler.queues[priority]);
    mutex_unlock(&scheduler.lock);

    pr_info("Added task %d (priority: %d)\n", task->id, priority);
    wake_up(&scheduler.task_waitq);
    return task->id;

free_resources:
    kfree(task->resources);
free_task:
    kfree(task);
    return ret;
}

/* ================================================================== */
/*  Resource acquire / release                                          */
/* ================================================================== */
int acquire_resources(const int *resources, int resource_count, int task_id)
{
    unsigned long flags;
    int i, success = 1;

    spin_lock_irqsave(&resource_mgr.lock, flags);

    if (task_holds_resources(task_id)) {
        spin_unlock_irqrestore(&resource_mgr.lock, flags);
        return -EINVAL;
    }

    for (i = 0; i < resource_count; i++) {
        int res = resources[i];
        if (res < 0 || res >= NUM_RESOURCES) {
            spin_unlock_irqrestore(&resource_mgr.lock, flags);
            return -EINVAL;
        }
        if (resource_mgr.info[res].count <= 0) {
            success = 0;
            break;
        }
    }

    if (success) {
        for (i = 0; i < resource_count; i++) {
            int res = resources[i];
            resource_mgr.info[res].count--;
            resource_mgr.info[res].holders[task_id] = 1;
        }
    }

    spin_unlock_irqrestore(&resource_mgr.lock, flags);
    return success ? 0 : -EAGAIN;
}

void release_resources(const int *resources, int resource_count, int task_id)
{
    unsigned long flags;
    int i;

    spin_lock_irqsave(&resource_mgr.lock, flags);

    for (i = 0; i < resource_count; i++) {
        int res = resources[i];
        if (res >= 0 && res < NUM_RESOURCES
                && resource_mgr.info[res].holders[task_id]) {
            resource_mgr.info[res].count++;
            resource_mgr.info[res].holders[task_id] = 0;
            if (resource_mgr.info[res].count > resource_mgr.info[res].max_count) {
                pr_warn("Resource %d count overflow clamped\n", res);
                resource_mgr.info[res].count = resource_mgr.info[res].max_count;
            }
            wake_up(&resource_mgr.waitq[res]);
        }
    }

    spin_unlock_irqrestore(&resource_mgr.lock, flags);
    wake_up(&scheduler.task_waitq);
}

/* ================================================================== */
/*  Legacy system call implementations                                  */
/*  (kept for reference; the ioctl interface is preferred for modules) */
/* ================================================================== */
SYSCALL_DEFINE4(add_task, int, priority, int, duration,
                const int __user *, resources, int, resource_count)
{
    int *kresources, ret;

    if (resource_count <= 0 || resource_count > NUM_RESOURCES)
        return -EINVAL;

    kresources = kmalloc_array(resource_count, sizeof(int), GFP_KERNEL);
    if (!kresources) return -ENOMEM;

    if (copy_from_user(kresources, resources, sizeof(int) * resource_count)) {
        kfree(kresources);
        return -EFAULT;
    }

    ret = add_task_to_queue(priority, duration, kresources, resource_count);
    kfree(kresources);
    return ret;
}

SYSCALL_DEFINE0(schedule_tasks)
{
    if (!scheduler.scheduler_thread)
        return kqueue_init_scheduler();
    return 0;
}

SYSCALL_DEFINE2(acquire_resources,
                const int __user *, resources, int, resource_count)
{
    int *kresources, ret;

    if (resource_count <= 0 || resource_count > NUM_RESOURCES)
        return -EINVAL;

    kresources = kmalloc_array(resource_count, sizeof(int), GFP_KERNEL);
    if (!kresources) return -ENOMEM;

    if (copy_from_user(kresources, resources, sizeof(int) * resource_count)) {
        kfree(kresources);
        return -EFAULT;
    }

    ret = acquire_resources(kresources, resource_count, current->pid);
    kfree(kresources);
    return ret;
}

SYSCALL_DEFINE2(release_resources,
                const int __user *, resources, int, resource_count)
{
    int *kresources;

    if (resource_count <= 0 || resource_count > NUM_RESOURCES)
        return -EINVAL;

    kresources = kmalloc_array(resource_count, sizeof(int), GFP_KERNEL);
    if (!kresources) return -ENOMEM;

    if (copy_from_user(kresources, resources, sizeof(int) * resource_count)) {
        kfree(kresources);
        return -EFAULT;
    }

    release_resources(kresources, resource_count, current->pid);
    kfree(kresources);
    return 0;
}

/* ================================================================== */
/*  Character device file operations (Fix 1)                          */
/* ================================================================== */

static int kqueue_dev_open(struct inode *inode, struct file *file)
{
    return 0;   /* no per-file state needed */
}

static int kqueue_dev_release(struct inode *inode, struct file *file)
{
    return 0;
}

/*
 * kqueue_ioctl — single entry point for all /dev/kscheduler commands.
 *
 * Using ioctl on a character device is the portable, kernel-module-correct
 * alternative to patching the syscall table.  Every command copies its
 * argument struct from user space, processes it, and (where applicable)
 * copies results back.
 */
static long kqueue_ioctl(struct file *file,
                         unsigned int cmd, unsigned long arg)
{
    switch (cmd) {

    /* ---- IOCTL_ADD_TASK ------------------------------------------- */
    case IOCTL_ADD_TASK: {
        struct ioctl_add_task_args args;
        long ret;

        if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
            return -EFAULT;

        ret = add_task_to_queue(args.priority, args.duration,
                                args.resources, args.resource_count);
        if (ret < 0)
            return ret;

        args.result = (int)ret;   /* task ID */
        if (copy_to_user((void __user *)arg, &args, sizeof(args)))
            return -EFAULT;
        return 0;
    }

    /* ---- IOCTL_SCHEDULE ------------------------------------------- */
    case IOCTL_SCHEDULE:
        if (!scheduler.scheduler_thread)
            return kqueue_init_scheduler();
        return 0;

    /* ---- IOCTL_ACQUIRE_RES ---------------------------------------- */
    case IOCTL_ACQUIRE_RES: {
        struct ioctl_resource_args args;
        if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
            return -EFAULT;
        return acquire_resources(args.resources, args.resource_count,
                                 current->pid);
    }

    /* ---- IOCTL_RELEASE_RES ---------------------------------------- */
    case IOCTL_RELEASE_RES: {
        struct ioctl_resource_args args;
        if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
            return -EFAULT;
        release_resources(args.resources, args.resource_count, current->pid);
        return 0;
    }

    /* ---- IOCTL_SET_RES_COUNT -------------------------------------- */
    case IOCTL_SET_RES_COUNT: {
        struct ioctl_set_resource_args args;
        if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
            return -EFAULT;
        return kqueue_set_resource_count(args.resource_id, args.new_count);
    }

    default:
        return -ENOTTY;   /* unknown ioctl */
    }
}

static const struct file_operations kqueue_fops = {
    .owner          = THIS_MODULE,
    .open           = kqueue_dev_open,
    .release        = kqueue_dev_release,
    .unlocked_ioctl = kqueue_ioctl,
};

/* ================================================================== */
/*  Module init / exit                                                 */
/* ================================================================== */
static int __init kqueue_module_init(void)
{
    int ret;
    dev_t dev;

    /* Allocate a dynamic major number */
    ret = alloc_chrdev_region(&dev, 0, 1, "kscheduler");
    if (ret < 0) {
        pr_err("Failed to allocate char device region: %d\n", ret);
        return ret;
    }
    kqueue_major = MAJOR(dev);

    /* Register the cdev */
    cdev_init(&kqueue_cdev, &kqueue_fops);
    kqueue_cdev.owner = THIS_MODULE;
    ret = cdev_add(&kqueue_cdev, dev, 1);
    if (ret < 0) {
        pr_err("Failed to add cdev: %d\n", ret);
        unregister_chrdev_region(dev, 1);
        return ret;
    }

    /*
     * Create the device class and node (/dev/kscheduler).
     * NOTE: kernel >= 6.4 changed class_create() to a single-argument form.
     *       If you see a compile error here, replace THIS_MODULE with nothing:
     *         kqueue_class = class_create("kscheduler");
     */
    kqueue_class = class_create(THIS_MODULE, "kscheduler");
    if (IS_ERR(kqueue_class)) {
        pr_err("Failed to create device class\n");
        cdev_del(&kqueue_cdev);
        unregister_chrdev_region(dev, 1);
        return PTR_ERR(kqueue_class);
    }

    if (IS_ERR(device_create(kqueue_class, NULL,
                             MKDEV(kqueue_major, 0), NULL, "kscheduler"))) {
        pr_err("Failed to create device node\n");
        class_destroy(kqueue_class);
        cdev_del(&kqueue_cdev);
        unregister_chrdev_region(dev, 1);
        return -ENOMEM;
    }

    pr_info("Kernel task scheduler module loaded — /dev/kscheduler ready\n");
    return kqueue_init_scheduler();
}

static void __exit kqueue_module_exit(void)
{
    kqueue_cleanup_scheduler();

    device_destroy(kqueue_class, MKDEV(kqueue_major, 0));
    class_destroy(kqueue_class);
    cdev_del(&kqueue_cdev);
    unregister_chrdev_region(MKDEV(kqueue_major, 0), 1);

    pr_info("Kernel task scheduler module unloaded\n");
}

module_init(kqueue_module_init);
module_exit(kqueue_module_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Satya Thakur");
MODULE_DESCRIPTION("Kernel Task Scheduler — ioctl interface, runtime resource "
                   "config, wait-for-graph deadlock detection");
MODULE_VERSION("3.0");
