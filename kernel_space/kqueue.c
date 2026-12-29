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
#include <linux/workqueue.h>

/* Global scheduler and resource manager instances */
static kernel_scheduler_t         scheduler;
static kernel_resource_manager_t  resource_mgr;

/* ------------------------------------------------------------------ */
/*  Character device state                                            */
/* ------------------------------------------------------------------ */
static int            kqueue_major;
static struct class  *kqueue_class;
static struct cdev    kqueue_cdev;

/* Forward declarations */
static int task_holds_resources(int task_id);

/* ================================================================== */
/*  Resource manager initialisation                                   */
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
/*  Runtime resource reconfiguration                                  */
/* ================================================================== */
int kqueue_set_resource_count(int resource_id, int new_count)
{
    unsigned long flags;
    int old_max, delta;

    if (resource_id < 0 || resource_id >= NUM_RESOURCES ||
        new_count < 1 || new_count > MAX_RESOURCE_INSTANCES) {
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
/*  Aging check — caller MUST hold scheduler.lock                     */
/* ================================================================== */
static void check_aging(struct list_head *queue)
{
    kernel_task_t *task, *tmp;
    ktime_t now = ktime_get();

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
/*  Deadlock detection — Wait-For Graph (WFG) DFS Cycle Detection      */
/* ================================================================== */

static int kernel_dfs_has_cycle(int node,
                                int adj[][MAX_WAITING_TASKS], int adj_sz[],
                                int n, int *visited, int *on_stack)
{
    int i;
    visited[node]  = 1;
    on_stack[node] = 1;

    for (i = 0; i < adj_sz[node]; i++) {
        int nb = adj[node][i];
        if (nb < 0 || nb >= n) continue;
        if (!visited[nb]) {
            if (kernel_dfs_has_cycle(nb, adj, adj_sz, n, visited, on_stack))
                return 1;
        } else if (on_stack[nb]) {
            return 1;   /* Cycle detected */
        }
    }

    on_stack[node] = 0;
    return 0;
}

/*
 * detect_deadlock — constructs a directed Wait-For Graph and executes DFS.
 * Returns 1 if a true circular wait cycle exists, 0 otherwise.
 *
 * The graph takes about 17 KB, more than a whole 16 KB kernel stack, so the
 * buffers are static. That is safe because only the scheduler thread calls
 * this function, with scheduler.lock held.
 */
static int detect_deadlock(void)
{
    unsigned long flags;
    kernel_task_t *task;
    int n = 0, i, r, slot, j;
    static int waiting_ids[MAX_WAITING_TASKS];
    static int adj[MAX_WAITING_TASKS][MAX_WAITING_TASKS];
    static int adj_sz[MAX_WAITING_TASKS];
    static int visited[MAX_WAITING_TASKS];
    static int on_stack[MAX_WAITING_TASKS];

    spin_lock_irqsave(&resource_mgr.lock, flags);

    /* 1. Snapshot waiting task IDs */
    list_for_each_entry(task, &scheduler.waiting_queue, list) {
        if (n < MAX_WAITING_TASKS)
            waiting_ids[n++] = task->id;
    }

    if (n <= 1) {
        spin_unlock_irqrestore(&resource_mgr.lock, flags);
        return 0;
    }

    /* 2. Build Wait-For Graph */
    memset(adj, 0, sizeof(adj));
    memset(adj_sz, 0, sizeof(adj_sz));

    i = 0;
    list_for_each_entry(task, &scheduler.waiting_queue, list) {
        if (i >= n) break;
        for (r = 0; r < task->resource_count; r++) {
            int res = task->resources[r];
            if (res < 0 || res >= NUM_RESOURCES) continue;
            if (resource_mgr.info[res].count > 0) continue; /* Not exhausted */

            /* Resource exhausted: check if holder is another waiting task */
            for (slot = 0; slot < resource_mgr.info[res].max_count; slot++) {
                int holder_id = resource_mgr.info[res].holders[slot];
                if (holder_id == 0) continue;
                for (j = 0; j < n; j++) {
                    if (i != j && waiting_ids[j] == holder_id) {
                        if (adj_sz[i] < MAX_WAITING_TASKS)
                            adj[i][adj_sz[i]++] = j;
                    }
                }
            }
        }
        i++;
    }

    spin_unlock_irqrestore(&resource_mgr.lock, flags);

    /* 3. Run DFS cycle detection */
    memset(visited, 0, sizeof(visited));
    memset(on_stack, 0, sizeof(on_stack));

    for (i = 0; i < n; i++) {
        if (!visited[i]) {
            if (kernel_dfs_has_cycle(i, adj, adj_sz, n, visited, on_stack))
                return 1;
        }
    }

    return 0;
}

/* ================================================================== */
/*  Task execution via Kernel Workqueue (Non-blocking kthread)        */
/* ================================================================== */

static void execute_task_work(struct work_struct *work)
{
    kernel_task_t *task = container_of(work, kernel_task_t, work);
    task->state = TASK_RUNNING;
    pr_info("Executing task %d (priority: %d, duration: %dms)\n",
            task->id, task->priority, task->duration);

    msleep(task->duration);

    release_resources(task->resources, task->resource_count, task->id);
    task->state = TASK_COMPLETED;
    kfree(task->resources);
    kfree(task);

    wake_up(&scheduler.task_waitq);
}

static int task_holds_resources(int task_id)
{
    int i, slot;
    for (i = 0; i < NUM_RESOURCES; i++) {
        for (slot = 0; slot < resource_mgr.info[i].max_count; slot++) {
            if (resource_mgr.info[i].holders[slot] == task_id)
                return 1;
        }
    }
    return 0;
}

/* ================================================================== */
/*  Scheduler kthread loop                                            */
/* ================================================================== */
static int scheduler_thread_func(void *data)
{
    kernel_task_t *task, *tmp;
    int i;

    while (!kthread_should_stop()) {
        mutex_lock(&scheduler.lock);

        /* 1. Age tasks in all queues */
        for (i = 0; i < PRIORITY_COUNT; i++)
            check_aging(&scheduler.queues[i]);
        check_aging(&scheduler.waiting_queue);

        /* 2. Resolve circular wait deadlock if detected */
        if (detect_deadlock()) {
            if (!list_empty(&scheduler.waiting_queue)) {
                task = list_first_entry(&scheduler.waiting_queue,
                                        kernel_task_t, list);
                list_del(&task->list);
                pr_warn("Deadlock resolved: aborting task %d\n", task->id);
                task->state = TASK_ABORTED;
                release_resources(task->resources, task->resource_count, task->id);
                kfree(task->resources);
                kfree(task);
            }
        }

        /* 3. Re-evaluate waiting queue for newly satisfiable tasks */
        list_for_each_entry_safe(task, tmp, &scheduler.waiting_queue, list) {
            if (acquire_resources(task->resources, task->resource_count, task->id) == 0) {
                list_del(&task->list);
                INIT_WORK(&task->work, execute_task_work);
                schedule_work(&task->work);
            }
        }

        /* 4. Dispatch tasks in priority order: HIGH → MEDIUM → LOW */
        for (i = 0; i < PRIORITY_COUNT; i++) {
            if (!list_empty(&scheduler.queues[i])) {
                task = list_first_entry(&scheduler.queues[i],
                                        kernel_task_t, list);
                if (acquire_resources(task->resources, task->resource_count, task->id) == 0) {
                    list_del(&task->list);
                    INIT_WORK(&task->work, execute_task_work);
                    schedule_work(&task->work);
                } else {
                    list_move_tail(&task->list, &scheduler.waiting_queue);
                }
            }
        }

        mutex_unlock(&scheduler.lock);
        msleep(10);  /* 10ms polling interval */
    }
    return 0;
}

/* ================================================================== */
/*  Scheduler lifecycle                                               */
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

    /* Wait for running asynchronous worker tasks to finish cleanly */
    flush_scheduled_work();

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
/*  add_task_to_queue                                                 */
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
/*  Resource acquire / release (Thread-safe & PID-safe)               */
/* ================================================================== */
int acquire_resources(const int *resources, int resource_count, int task_id)
{
    unsigned long flags;
    int needed[NUM_RESOURCES] = {0};
    int i, slot, success = 1;

    spin_lock_irqsave(&resource_mgr.lock, flags);

    /* Prevent duplicate acquisitions by the same task */
    if (task_holds_resources(task_id)) {
        spin_unlock_irqrestore(&resource_mgr.lock, flags);
        return -EINVAL;
    }

    /* A task may list the same resource more than once, so total the demand per type */
    for (i = 0; i < resource_count; i++) {
        int res = resources[i];
        if (res < 0 || res >= NUM_RESOURCES) {
            spin_unlock_irqrestore(&resource_mgr.lock, flags);
            return -EINVAL;
        }
        needed[res]++;
    }

    /* Phase 1: All-or-nothing availability check against the total demand */
    for (i = 0; i < NUM_RESOURCES; i++) {
        if (resource_mgr.info[i].count < needed[i]) {
            success = 0;
            break;
        }
    }

    /* Phase 2: Atomic acquisition and bounded slot assignment */
    if (success) {
        for (i = 0; i < resource_count; i++) {
            int res = resources[i];
            resource_mgr.info[res].count--;
            for (slot = 0; slot < resource_mgr.info[res].max_count; slot++) {
                if (resource_mgr.info[res].holders[slot] == 0) {
                    resource_mgr.info[res].holders[slot] = task_id;
                    break;
                }
            }
        }
    }

    spin_unlock_irqrestore(&resource_mgr.lock, flags);
    return success ? 0 : -EAGAIN;
}

void release_resources(const int *resources, int resource_count, int task_id)
{
    unsigned long flags;
    int i, slot;

    spin_lock_irqsave(&resource_mgr.lock, flags);

    for (i = 0; i < resource_count; i++) {
        int res = resources[i];
        if (res >= 0 && res < NUM_RESOURCES) {
            int found = 0;
            for (slot = 0; slot < resource_mgr.info[res].max_count; slot++) {
                if (resource_mgr.info[res].holders[slot] == task_id) {
                    resource_mgr.info[res].holders[slot] = 0;
                    found = 1;
                    break;
                }
            }
            if (found) {
                resource_mgr.info[res].count++;
                if (resource_mgr.info[res].count > resource_mgr.info[res].max_count)
                    resource_mgr.info[res].count = resource_mgr.info[res].max_count;
                wake_up(&resource_mgr.waitq[res]);
            }
        }
    }

    spin_unlock_irqrestore(&resource_mgr.lock, flags);
    wake_up(&scheduler.task_waitq);
}

/* ================================================================== */
/*  Legacy system call implementations                                */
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
/*  Character device file operations                                  */
/* ================================================================== */
static int kqueue_dev_open(struct inode *inode, struct file *file)
{
    return 0;
}

static int kqueue_dev_release(struct inode *inode, struct file *file)
{
    return 0;
}

static long kqueue_ioctl(struct file *file,
                         unsigned int cmd, unsigned long arg)
{
    switch (cmd) {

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

    case IOCTL_SCHEDULE:
        if (!scheduler.scheduler_thread)
            return kqueue_init_scheduler();
        return 0;

    case IOCTL_ACQUIRE_RES: {
        struct ioctl_resource_args args;
        if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
            return -EFAULT;
        return acquire_resources(args.resources, args.resource_count,
                                 current->pid);
    }

    case IOCTL_RELEASE_RES: {
        struct ioctl_resource_args args;
        if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
            return -EFAULT;
        release_resources(args.resources, args.resource_count, current->pid);
        return 0;
    }

    case IOCTL_SET_RES_COUNT: {
        struct ioctl_set_resource_args args;
        if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
            return -EFAULT;
        return kqueue_set_resource_count(args.resource_id, args.new_count);
    }

    default:
        return -ENOTTY;
    }
}

static const struct file_operations kqueue_fops = {
    .owner          = THIS_MODULE,
    .open           = kqueue_dev_open,
    .release        = kqueue_dev_release,
    .unlocked_ioctl = kqueue_ioctl,
};

/* ================================================================== */
/*  Module init / exit                                                */
/* ================================================================== */
static int __init kqueue_module_init(void)
{
    int ret;
    dev_t dev;

    ret = alloc_chrdev_region(&dev, 0, 1, "kscheduler");
    if (ret < 0) {
        pr_err("Failed to allocate chrdev region: %d\n", ret);
        return ret;
    }
    kqueue_major = MAJOR(dev);

    cdev_init(&kqueue_cdev, &kqueue_fops);
    kqueue_cdev.owner = THIS_MODULE;
    ret = cdev_add(&kqueue_cdev, dev, 1);
    if (ret < 0) {
        pr_err("Failed to add cdev: %d\n", ret);
        unregister_chrdev_region(dev, 1);
        return ret;
    }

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
MODULE_DESCRIPTION("Kernel Task Scheduler — ioctl interface, async workqueue, "
                   "runtime resource config, wait-for-graph DFS deadlock detection");
MODULE_VERSION("3.1");
