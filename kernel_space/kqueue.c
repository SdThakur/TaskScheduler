#include "kqueue.h"
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/module.h>

/* Global instances */
static kernel_scheduler_t scheduler;
static kernel_resource_manager_t resource_mgr;

/* Aging check — caller must hold scheduler.lock */
static void check_aging(struct list_head *queue)
{
    kernel_task_t *task, *tmp;
    ktime_t now = ktime_get();
    
    /* BUG 4 FIX: Do NOT lock here; the caller (scheduler_thread_func)
     * already holds scheduler.lock. Locking again would deadlock. */
    list_for_each_entry_safe(task, tmp, queue, list) {
        if (ktime_ms_delta(now, task->enqueue_time) > scheduler.aging_threshold_ms) {
            if (task->priority > PRIORITY_HIGH) {
                task->priority--;
                pr_info("Task %d priority boosted to %d\n",
                      task->id, task->priority);
                
                list_del(&task->list);
                list_add_tail(&task->list, &scheduler.queues[task->priority]);
                task->enqueue_time = now;
            }
        }
    }
}

static void init_resource_manager(void)
{
    int i;
    spin_lock_init(&resource_mgr.lock);
    
    for (i = 0; i < NUM_RESOURCES; i++) {
        init_waitqueue_head(&resource_mgr.waitq[i]);
        resource_mgr.info[i].max_count = (i == RESOURCE_A) ? 2 : 
                                       (i == RESOURCE_B) ? 3 : 1;
        resource_mgr.info[i].count = resource_mgr.info[i].max_count;
        memset(resource_mgr.info[i].holders, 0, sizeof(resource_mgr.info[i].holders));
    }
}

/* Deadlock detection */
static int detect_deadlock(void)
{
    unsigned long flags;
    kernel_task_t *task;
    int deadlock = 1;
    
    spin_lock_irqsave(&resource_mgr.lock, flags);
    
    list_for_each_entry(task, &scheduler.waiting_queue, list) {
        int can_progress = 0;
        for (int i = 0; i < task->resource_count; i++) {
            int res = task->resources[i];
            if (resource_mgr.info[res].count > 0) {
                can_progress = 1;
                break;
            }
        }
        if (can_progress) {
            deadlock = 0;
            break;
        }
    }
    
    spin_unlock_irqrestore(&resource_mgr.lock, flags);
    return deadlock;
}

/* Execute a task */
static void execute_task(kernel_task_t *task)
{
    task->state = TASK_RUNNING;
    pr_info("Executing task %d (priority: %d)\n",
          task->id, task->priority);
    
    msleep(task->duration);
    
    /* BUG 2 FIX: Pass task->id as required third argument */
    release_resources(task->resources, task->resource_count, task->id);
    task->state = TASK_COMPLETED;
    kfree(task->resources);
    kfree(task);
}

/* Try to acquire resources and run task.
 * Caller must hold scheduler.lock; this function does NOT release it. */
static int try_acquire_and_run(kernel_task_t *task)
{
    /* BUG 3 FIX: Pass task->id as required third argument.
     * BUG 5 FIX: Do NOT unlock scheduler.lock here — the caller
     * (scheduler_thread_func) owns the lock and will unlock it after
     * the loop. Unlocking here caused a double-unlock. */
    if (acquire_resources(task->resources, task->resource_count, task->id) == 0) {
        list_del(&task->list);
        execute_task(task);
        return 1;
    }
    return 0;
}

/* Helper to check if task holds any resources */
static int task_holds_resources(int task_id)
{
    int i, j;
    for (i = 0; i < NUM_RESOURCES; i++) {
        if (resource_mgr.info[i].holders[task_id]) {
            return 1;
        }
    }
    return 0;
}

/* Scheduler thread */
static int scheduler_thread_func(void *data)
{
    while (!kthread_should_stop()) {
        mutex_lock(&scheduler.lock);
        
        /* Check for aging */
        for (int i = 0; i < PRIORITY_COUNT; i++) {
            check_aging(&scheduler.queues[i]);
        }
        check_aging(&scheduler.waiting_queue);
        
        /* Deadlock resolution */
        if (detect_deadlock()) {
            if (!list_empty(&scheduler.waiting_queue)) {
                kernel_task_t *task = list_first_entry(&scheduler.waiting_queue,
                                                     kernel_task_t, list);
                list_del(&task->list);
                pr_warn("Deadlock resolved by aborting task %d\n", task->id);
                task->state = TASK_ABORTED;
                kfree(task->resources);
                kfree(task);
            }
        }
        
        /* Process tasks in priority order */
        for (int i = 0; i < PRIORITY_COUNT; i++) {
            if (!list_empty(&scheduler.queues[i])) {
                kernel_task_t *task = list_first_entry(&scheduler.queues[i],
                                                     kernel_task_t, list);
                if (try_acquire_and_run(task)) {
                    continue;
                }
                list_move_tail(&task->list, &scheduler.waiting_queue);
            }
        }
        
        mutex_unlock(&scheduler.lock);
        msleep(10); /* Avoid busy waiting */
    }
    return 0;
}

/* Initialize scheduler */
int kqueue_init_scheduler(void)
{
    int i;
    
    /* Initialize queues */
    for (i = 0; i < PRIORITY_COUNT; i++) {
        INIT_LIST_HEAD(&scheduler.queues[i]);
    }
    INIT_LIST_HEAD(&scheduler.waiting_queue);
    
    mutex_init(&scheduler.lock);
    init_waitqueue_head(&scheduler.task_waitq);
    scheduler.aging_threshold_ms = 5000;
    scheduler.stop_scheduler = false;
    
    /* BUG 1 FIX: The previous code referenced resource_mgr.max_counts[]
     * and resource_mgr.counts[] which do not exist on kernel_resource_manager_t.
     * The correct fields are resource_mgr.info[i].max_count and .count.
     * init_resource_manager() already handles this correctly — call it instead. */
    init_resource_manager();
    
    /* Start scheduler thread */
    scheduler.scheduler_thread = kthread_run(scheduler_thread_func, NULL, "kscheduler");
    if (IS_ERR(scheduler.scheduler_thread)) {
        pr_err("Failed to create scheduler thread\n");
        return PTR_ERR(scheduler.scheduler_thread);
    }
    
    pr_info("Kernel task scheduler initialized\n");
    return 0;
}

/* Cleanup scheduler */
void kqueue_cleanup_scheduler(void)
{
    kernel_task_t *task, *tmp;
    int i;
    
    if (scheduler.scheduler_thread) {
        kthread_stop(scheduler.scheduler_thread);
    }
    
    mutex_lock(&scheduler.lock);
    
    /* Clean all queues */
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

/* Add task to queue */
int add_task_to_queue(int priority, int duration, 
                     const int *resources, int resource_count)
{
    static atomic_t task_id = ATOMIC_INIT(0);
    kernel_task_t *task;
    int i, ret = 0;
    
    /* Validate input */
    if (priority < PRIORITY_HIGH || priority >= PRIORITY_COUNT) {
        pr_err("Invalid priority level: %d\n", priority);
        return -EINVAL;
    }
    
    if (duration <= 0) {
        pr_err("Invalid duration: %d\n", duration);
        return -EINVAL;
    }
    
    if (resource_count <= 0 || resource_count > NUM_RESOURCES) {
        pr_err("Invalid resource count: %d\n", resource_count);
        return -EINVAL;
    }
    
    if (!resources) {
        pr_err("NULL resources pointer\n");
        return -EINVAL;
    }

    /* Allocate task */
    task = kzalloc(sizeof(*task), GFP_KERNEL);
    if (!task) {
        pr_err("Failed to allocate task\n");
        return -ENOMEM;
    }
    
    /* Allocate resources */
    task->resources = kmalloc_array(resource_count, sizeof(int), GFP_KERNEL);
    if (!task->resources) {
        pr_err("Failed to allocate resources\n");
        ret = -ENOMEM;
        goto free_task;
    }
    
    /* Copy and validate resources */
    for (i = 0; i < resource_count; i++) {
        if (resources[i] < 0 || resources[i] >= NUM_RESOURCES) {
            pr_err("Invalid resource ID: %d\n", resources[i]);
            ret = -EINVAL;
            goto free_resources;
        }
        task->resources[i] = resources[i];
    }
    
    /* Initialize task */
    task->id = atomic_inc_return(&task_id);
    task->priority = priority;
    task->duration = duration;
    task->resource_count = resource_count;
    task->enqueue_time = ktime_get();
    task->state = TASK_QUEUED;
    INIT_LIST_HEAD(&task->list);
    
    /* Add to queue */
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

/* Acquire resources */
int acquire_resources(const int *resources, int resource_count, int task_id)
{
    unsigned long flags;
    int i, success = 1;
    
    spin_lock_irqsave(&resource_mgr.lock, flags);
    
    /* Check if task already holds any resources */
    if (task_holds_resources(task_id)) {
        spin_unlock_irqrestore(&resource_mgr.lock, flags);
        return -EINVAL; // Can't acquire if already holding resources
    }
    
    /* Check availability */
    for (i = 0; i < resource_count; i++) {
        int res = resources[i];
        if (res < 0 || res >= NUM_RESOURCES) {
            spin_unlock_irqrestore(&resource_mgr.lock, flags);
            return -EINVAL; // Genuinely invalid resource ID
        }
        if (resource_mgr.info[res].count <= 0) {
            success = 0;
            break;
        }
    }
    
    /* If available, acquire atomically */
    if (success) {
        for (i = 0; i < resource_count; i++) {
            int res = resources[i];
            resource_mgr.info[res].count--;
            resource_mgr.info[res].holders[task_id] = 1;
        }
    }
    
    spin_unlock_irqrestore(&resource_mgr.lock, flags);
    return success ? 0 : -EAGAIN; // Return 0 for success, -EAGAIN for failure
}


/* Release resources */
void release_resources(const int *resources, int resource_count, int task_id)
{
    unsigned long flags;
    int i;
    
    spin_lock_irqsave(&resource_mgr.lock, flags);
    
    for (i = 0; i < resource_count; i++) {
        int res = resources[i];
        if (res >= 0 && res < NUM_RESOURCES) {
            /* Only release if task actually holds this resource */
            if (resource_mgr.info[res].holders[task_id]) {
                resource_mgr.info[res].count++;
                resource_mgr.info[res].holders[task_id] = 0;
                if (resource_mgr.info[res].count > resource_mgr.info[res].max_count) {
                    pr_warn("Resource %d count overflow\n", res);
                    resource_mgr.info[res].count = resource_mgr.info[res].max_count;
                }
                wake_up(&resource_mgr.waitq[res]);
            }
        }
    }
    
    spin_unlock_irqrestore(&resource_mgr.lock, flags);
    wake_up(&scheduler.task_waitq);
}

/* System call implementations */
SYSCALL_DEFINE4(add_task, int, priority, int, duration, 
               const int __user *, resources, int, resource_count)
{
    int *kresources, ret;
    
    if (resource_count <= 0 || resource_count > NUM_RESOURCES)
        return -EINVAL;
        
    kresources = kmalloc_array(resource_count, sizeof(int), GFP_KERNEL);
    if (!kresources)
        return -ENOMEM;
        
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
    if (!scheduler.scheduler_thread) {
        return kqueue_init_scheduler();
    }
    return 0;
}

SYSCALL_DEFINE2(acquire_resources, const int __user *, resources, int, resource_count)
{
    int *kresources, ret;
    
    if (resource_count <= 0 || resource_count > NUM_RESOURCES)
        return -EINVAL;
        
    kresources = kmalloc_array(resource_count, sizeof(int), GFP_KERNEL);
    if (!kresources)
        return -ENOMEM;
        
    if (copy_from_user(kresources, resources, sizeof(int) * resource_count)) {
        kfree(kresources);
        return -EFAULT;
    }
    
    ret = acquire_resources(kresources, resource_count, current->pid);
    kfree(kresources);
    
    /* BUG 6 FIX: acquire_resources() already returns 0 on success and
     * -EAGAIN on failure. The original `ret ? 0 : -EAGAIN` inverted this.
     * Simply return ret directly. */
    return ret;
}

SYSCALL_DEFINE2(release_resources, const int __user *, resources, int, resource_count)
{
    int *kresources;
    
    if (resource_count <= 0 || resource_count > NUM_RESOURCES)
        return -EINVAL;
        
    kresources = kmalloc_array(resource_count, sizeof(int), GFP_KERNEL);
    if (!kresources)
        return -ENOMEM;
        
    if (copy_from_user(kresources, resources, sizeof(int) * resource_count)) {
        kfree(kresources);
        return -EFAULT;
    }
    
    release_resources(kresources, resource_count, current->pid);
    kfree(kresources);
    return 0;
}

/* Module initialization */
static int __init kqueue_module_init(void)
{
    pr_info("Kernel task scheduler module loaded\n");
    return kqueue_init_scheduler();
}

static void __exit kqueue_module_exit(void)
{
    kqueue_cleanup_scheduler();
    pr_info("Kernel task scheduler module unloaded\n");
}

module_init(kqueue_module_init);
module_exit(kqueue_module_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Your Name");
MODULE_DESCRIPTION("Advanced Kernel Task Scheduler with Resource Management");
MODULE_VERSION("2.0");
