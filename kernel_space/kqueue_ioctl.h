/*
 * kqueue_ioctl.h — Shared ioctl interface for /dev/kscheduler
 *
 * This header is included by BOTH the kernel module (kqueue.c) and the
 * user-space test program (kernel_tests.c).  It defines the ioctl command
 * numbers and argument structures that form the public ABI of the device.
 *
 * Using ioctl on a character device is the correct, kernel-portable way
 * for a loadable module to expose an interface to user space.  It works on
 * any unmodified Linux kernel, unlike the original hardcoded syscall numbers
 * (449-452) which required patching the kernel's syscall table.
 */

#ifndef _KQUEUE_IOCTL_H
#define _KQUEUE_IOCTL_H

/* Pull in _IO / _IOR / _IOW / _IOWR from the right place */
#ifdef __KERNEL__
#  include <linux/ioctl.h>
#else
#  include <sys/ioctl.h>
#endif

/* Path to the character device created by the kernel module */
#define KSCHEDULER_DEVICE   "/dev/kscheduler"

/* ioctl magic byte — must be unique across drivers on the system.
 * 'k' is documented as available in Documentation/userspace-api/ioctl/ioctl-number.rst */
#define KSCHEDULER_IOCTL_MAGIC  'k'

/* Max resources per task — must match NUM_RESOURCES in kqueue.h */
#define IOCTL_NUM_RESOURCES  3

/* ------------------------------------------------------------------ */
/*  Argument structures                                                 */
/* ------------------------------------------------------------------ */

/**
 * struct ioctl_add_task_args - argument for IOCTL_ADD_TASK
 * @priority:       0 = HIGH, 1 = MEDIUM, 2 = LOW
 * @duration:       simulated run time in milliseconds (> 0)
 * @resources:      array of resource IDs (0=A, 1=B, 2=C)
 * @resource_count: number of valid entries in @resources (1 – IOCTL_NUM_RESOURCES)
 * @result:         [out] kernel fills this with the assigned task ID on success
 */
struct ioctl_add_task_args {
    int priority;
    int duration;
    int resources[IOCTL_NUM_RESOURCES];
    int resource_count;
    int result;   /* returned task ID; filled by kernel */
};

/**
 * struct ioctl_resource_args - argument for IOCTL_ACQUIRE_RES / IOCTL_RELEASE_RES
 * @resources:      resource IDs to acquire or release
 * @resource_count: number of valid entries
 */
struct ioctl_resource_args {
    int resources[IOCTL_NUM_RESOURCES];
    int resource_count;
};

/**
 * struct ioctl_set_resource_args - argument for IOCTL_SET_RES_COUNT
 * @resource_id: which resource to resize (0=A, 1=B, 2=C)
 * @new_count:   new maximum instance count (>= 1)
 */
struct ioctl_set_resource_args {
    int resource_id;
    int new_count;
};

/* ------------------------------------------------------------------ */
/*  ioctl command numbers                                               */
/* ------------------------------------------------------------------ */

/** Add a new task to the scheduler priority queue */
#define IOCTL_ADD_TASK      _IOWR(KSCHEDULER_IOCTL_MAGIC, 1, struct ioctl_add_task_args)

/** Start the scheduler kthread (idempotent if already running) */
#define IOCTL_SCHEDULE      _IO  (KSCHEDULER_IOCTL_MAGIC, 2)

/**
 * Atomically acquire all requested resources. They belong to the open file
 * and are released when it is closed, including when the process exits.
 */
#define IOCTL_ACQUIRE_RES   _IOW (KSCHEDULER_IOCTL_MAGIC, 3, struct ioctl_resource_args)

/** Release resources acquired through the same open file */
#define IOCTL_RELEASE_RES   _IOW (KSCHEDULER_IOCTL_MAGIC, 4, struct ioctl_resource_args)

/** Change a resource's maximum instance count at runtime */
#define IOCTL_SET_RES_COUNT _IOW (KSCHEDULER_IOCTL_MAGIC, 5, struct ioctl_set_resource_args)

#endif /* _KQUEUE_IOCTL_H */
