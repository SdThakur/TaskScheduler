# Task Scheduler with Priority and Resource Constraints

> A dual-layer C implementation of a priority-based task scheduler featuring deadlock prevention, aging-based starvation prevention, and concurrent resource management — implemented at both the **Linux kernel** and **user-space** levels.

---

## Table of Contents

- [Overview](#overview)
- [Architecture](#architecture)
- [Features](#features)
- [Project Structure](#project-structure)
- [Resources](#resources)
- [Prerequisites](#prerequisites)
- [Building](#building)
- [Running](#running)
- [Testing](#testing)
- [Operations (Kernel Module)](#operations-kernel-module)
- [Known Limitations](#known-limitations)
- [License](#license)

---

## Overview

This project implements a **task scheduler** that manages tasks with three priority levels (HIGH, MEDIUM, LOW) and three shared resource types (A, B, C). The scheduler is implemented twice — once as a user-space POSIX application, and once as a Linux kernel module — both sharing the same core design.

| Implementation | Layer | Mechanism |
|---|---|---|
| **User Space** | POSIX process | `pthreads`, `semaphores`, `mutexes` |
| **Kernel Space** | Linux kernel module | `kthreads`, `spinlocks`, `ioctl` |

Tasks are enqueued into priority queues, dispatched in order while acquiring resources atomically, and placed in a waiting queue when resources are unavailable. Because a task takes all of its resources at once or none, a waiting task never holds anything, so tasks cannot deadlock. A wait-for graph check runs as a safety net.

---

## Architecture

```
┌─────────────────────────────────────────────────────────┐
│                    Task Scheduler                        │
│                                                         │
│  ┌──────────┐   ┌────────────┐   ┌───────────┐         │
│  │  HIGH Q  │   │  MEDIUM Q  │   │   LOW Q   │         │
│  └────┬─────┘   └─────┬──────┘   └─────┬─────┘         │
│       └───────────────▼────────────────┘                │
│                  ┌────────────┐                         │
│                  │  Scheduler │◄── Aging Check          │
│                  └─────┬──────┘                         │
│          ┌─────────────▼─────────────┐                  │
│          │     Resource Manager      │                  │
│          │  [A: 2] [B: 3] [C: 1]    │                  │
│          └─────────────┬─────────────┘                  │
│          ┌─────────────▼─────────────┐                  │
│          │      Waiting Queue        │◄── Deadlock Det. │
│          └───────────────────────────┘                  │
└─────────────────────────────────────────────────────────┘
```

---

## Features

### Both Implementations

| Feature | Description |
|---|---|
| **Priority Queues** | Three queues: HIGH → MEDIUM → LOW. Queued tasks are dispatched in priority order. In the kernel, a lower-priority task starts first only if nothing above it can run with the free resources. In user space, blocked tasks rejoin their queue on a 500 ms retry, so a lower-priority task can start in between. |
| **Resource Management** | Three resource types with configurable instance counts. Acquisition is all-or-nothing. |
| **Deadlock Prevention** | All-or-nothing acquisition removes hold-and-wait, so waiting tasks cannot form a cycle. As a safety net, a wait-for graph check looks for cycles and would abort the head waiting task; the scheduler itself never triggers it. |
| **Aging / Anti-Starvation** | Tasks waiting beyond a threshold are boosted one priority level (LOW→MEDIUM, MEDIUM→HIGH). |
| **Thread / Kernel Safety** | All shared state is protected — mutexes in user space, spinlocks in kernel space. |

### User Space Only

| Feature | Description |
|---|---|
| **Producer-Consumer Model** | One producer generates random tasks; three consumer threads compete to execute them. |
| **Waiting Queue Monitor** | Dedicated thread retries blocked tasks and runs the safety-net deadlock check every 500 ms, and checks aging every 2 seconds. |
| **Graceful Shutdown** | 30-second timeout triggers a clean `force_shutdown` across all threads. |

### Kernel Space Only

| Feature | Description |
|---|---|
| **ioctl Interface** | 5 commands on `/dev/kscheduler` exposed to user space. |
| **Kernel Thread** | A dedicated `kthread` runs the scheduler loop without blocking the kernel. |
| **`copy_from_user` Safety** | All user-space pointer arguments are safely copied into kernel memory. |

---

## Project Structure

```
.
├── user_space/
│   ├── main.c          # Producer, consumers, waiting-queue monitor, main()
│   ├── queue.c         # Queue ops, resource manager, deadlock detection, aging
│   ├── queue.h         # Structs: task_t, queue_t, resource_manager_t
│   └── Makefile        # Builds ./scheduler
│
├── kernel_space/
│   ├── kqueue.c        # Kernel scheduler, resource manager, ioctl handler
│   ├── kqueue.h        # Structs: kernel_task_t, kernel_scheduler_t, resource_manager
│   └── Makefile        # Builds kernel module (kqueue.ko)
│
├── tests/
│   ├── user_tests.c    # Queue operations, thread-safety tests
│   ├── kernel_tests.c  # ioctl interface, invalid input, concurrency,
│   │                   # contention, resource exhaustion, priority ordering
│   └── Makefile        # Builds user_test and kernel_test binaries
│
└── README.md
```

---

## Resources

The scheduler manages three resource types with fixed instance counts:

| Resource | ID | Instances | Contention |
|---|---|---|---|
| **Resource A** | `0` | 2 | Medium |
| **Resource B** | `1` | 3 | Low |
| **Resource C** | `2` | 1 | High (single instance) |

Tasks request 1–2 resources simultaneously. If any requested resource is unavailable, the task is moved to the waiting queue.

---

## Prerequisites

- **Linux** operating system (x86-64)
- **GCC** compiler
- **POSIX Threads** library (`libpthread`, included with GCC on Linux)
- **GNU Make**
- **Linux kernel headers** (kernel module only):
  ```bash
  sudo apt install linux-headers-$(uname -r)   # Debian/Ubuntu
  sudo dnf install kernel-devel                # Fedora/RHEL
  ```

---

## Building

### User Space

```bash
cd user_space
make
# Produces: ./scheduler
```

### Kernel Space

> ⚠️ Requires Linux with matching kernel headers installed.

```bash
cd kernel_space
make
# Produces: kqueue.ko

# Load the module
sudo insmod kqueue.ko
dmesg | tail    # Confirm: "Kernel task scheduler initialized"

# Remove the module
sudo rmmod kqueue
```

### Tests

```bash
cd tests
make
# Produces: ./user_test  and  ./kernel_test
```

---

## Running

```bash
cd user_space
./scheduler
```

The scheduler will:
1. Start a producer generating up to 10 random tasks
2. Dispatch tasks via 3 consumer threads in HIGH → MEDIUM → LOW order
3. Move resource-blocked tasks to the waiting queue
4. Retry waiting tasks every 500 ms and check aging every 2 seconds
5. Exit cleanly once all tasks complete (or after 30-second timeout)

**Example output:**
```
[Producer] Task 1 (priority: 1, duration: 3s, resources: 2)
[Consumer] Processing Task 1 (priority: 1, duration: 3s)
[Producer] Task 2 (priority: 0, duration: 1s, resources: 2)
[Consumer] Task 2 waiting for resources (moved to waiting queue)
...
[Consumer] Completed Task 1
[Monitor] Moving Task 2 back to priority queue
[Consumer] Processing Task 2 (priority: 0, duration: 1s)
...
Execution Summary: Completed=10, Aborted=0, Total Accounted=10
All tasks completed cleanly. System exiting normally.
```

---

## Testing

### Automated Test Suite

```bash
cd tests
make test
# Builds and runs both unit tests and the 1,000-task automated stress test
```

### 1. User-Space Unit Tests (`./user_test`)
Covers:
- Basic enqueue / dequeue correctness & FIFO ordering
- Atomic resource manager (all-or-nothing acquisition, invariant validation)
- Multi-threaded producer-consumer concurrency
- Wait-For Graph (WFG) cycle check, using a circular wait built by hand
- Duplicate resource requests (one task asking for the same resource more than once)
- Shrinking a resource while it is in use

### 2. High-Throughput Stress Test (`./stress_test`)
Simulates heavy concurrent multi-client load across High, Medium, and Low priority tiers:
- **1,000 tasks** generated dynamically by 4 concurrent producers
- **8 concurrent consumers** executing tasks in strict priority order
- Continuous invariant checks ensuring `0 <= counts[res] <= max_counts[res]`
- Strict conservation validation (`completed + aborted == 1000`)
- Performance throughput and latency metrics reported on completion

### 3. Sanitizers & Memory Leak Verification
```bash
# Build with AddressSanitizer and UndefinedBehaviorSanitizer
make asan && ./stress_test

# Build with ThreadSanitizer (race condition verification)
make tsan && ./stress_test

# Run complete Valgrind memory leak check
make valgrind
```

### 4. Kernel-Space Tests (`./kernel_test`)

> ⚠️ Load the kernel module first: `sudo insmod kernel_space/kqueue.ko`  
> Works on any standard Linux kernel with `/dev/kscheduler`.

```bash
cd tests
./kernel_test
```

| Test | What It Verifies |
|---|---|
| `test_system_calls` | The ioctls return correct values under valid input |
| `test_invalid_inputs` | Invalid priority/duration/resource count/ID rejected with `EINVAL` |
| `test_concurrent_access` | Fork-based concurrent task submission from parent and child |
| `test_resource_contention` | A process and queued tasks can compete for the same resources |
| `test_resource_exhaustion` | Third acquire of a 2-instance resource correctly returns `EAGAIN` |
| `test_priority_execution` | Tasks added out-of-order execute in HIGH → MEDIUM → LOW sequence (read back from `/dev/kmsg`) |
| `test_set_resource_count` | Dynamic runtime capacity expansion and shrinking under spinlock |
| `test_release_on_exit` | Killing a process releases what it held, and nothing held by others |

---

## Operations (Kernel Module)

These are reached through the ioctl commands listed in the next section.

### `add_task(priority, duration, resources[], resource_count)`

Adds a new task to the appropriate priority queue.

| Parameter | Type | Description |
|---|---|---|
| `priority` | `int` | `0`=HIGH, `1`=MEDIUM, `2`=LOW |
| `duration` | `int` | Execution time in milliseconds (must be > 0) |
| `resources` | `const int*` | Array of resource IDs (`0`, `1`, or `2`) |
| `resource_count` | `int` | Number of resources requested (1–3) |

**Returns:** Task ID on success · `-EINVAL` for invalid args · `-ENOMEM` on allocation failure

---

### `schedule_tasks()`

Starts the scheduler kthread if not already running.

**Returns:** `0` on success · negative error code on failure

---

### `acquire_resources(resources[], resource_count)`

Atomically acquires all requested resources. They belong to the open `/dev/kscheduler` handle they were requested through, and are released automatically when it is closed, including when the process exits or is killed. A handle shared with a child process, for example after `fork()`, stays open until both have closed it.

**Returns:** `0` on success · `-EAGAIN` if resources unavailable · `-EINVAL` for invalid input

---

### `release_resources(resources[], resource_count)`

Releases previously acquired resources back to the pool.

**Returns:** `0` on success (no-op if resources were not acquired through the same handle) · `-EINVAL` for an invalid `resource_count`

---

---

## ioctl Interface (Kernel Module)

The kernel module now exposes all operations through the `/dev/kscheduler` character device using `ioctl`. This replaces the original hardcoded syscall numbers and works on **any unmodified Linux kernel** with the module loaded.

| Command | Description |
|---|---|
| `IOCTL_ADD_TASK` | Add a new task; returns task ID in `args.result` |
| `IOCTL_SCHEDULE` | Start the scheduler kthread |
| `IOCTL_ACQUIRE_RES` | Atomically acquire all requested resources |
| `IOCTL_RELEASE_RES` | Release held resources |
| `IOCTL_SET_RES_COUNT` | Change a resource's capacity at runtime |

**Usage from C:**
```c
#include <fcntl.h>
#include <sys/ioctl.h>
#include "kernel_space/kqueue_ioctl.h"

int fd = open("/dev/kscheduler", O_RDWR);

struct ioctl_add_task_args args = {
    .priority = 0, .duration = 1000,
    .resources = {0, 1}, .resource_count = 2
};
ioctl(fd, IOCTL_ADD_TASK, &args);
printf("Task ID: %d\n", args.result);
```

---

## Design Improvements

The following limitations and architectural issues have been resolved:

| Limitation / Bug | Resolution |
|---|---|
| Hardcoded syscall numbers (449–452) required kernel patching | Replaced with `ioctl` character device `/dev/kscheduler` — works on any unmodified kernel |
| Aging only updated priority in-place; tasks stayed in the wrong queue | `check_aging()` now atomically extracts aged tasks under lock and re-enqueues them into the correct priority queue immediately |
| Resource counts (A:2, B:3, C:1) fixed at startup | `set_resource_count()` / `IOCTL_SET_RES_COUNT` allow runtime reconfiguration with spinlock protection |
| Deadlock detector used a heuristic (all tasks blocked = deadlock) | Replaced with a proper **Wait-For Graph (WFG) cycle detection via DFS** in both user and kernel space |
| TOCTOU race condition in resource checking & acquisition | Replaced separate check/acquire with atomic `try_acquire_resources()`, ensuring all-or-nothing allocation within a single lock |
| Kernel PID buffer overflow (`holders[MAX_TASKS]` indexed by PID) | Bounded holder slots to `MAX_RESOURCE_INSTANCES` (instances per resource), ensuring memory safety for any PID |
| Kernel scheduler lock serialized execution | Dispatched task execution to a dedicated kernel workqueue (`queue_work`), enabling concurrent non-blocking execution |
| Lack of high-throughput validation | Built automated stress test suite (`stress_test.c`) executing 1,000+ tasks with continuous invariant and leak checks |

---

## License

This project is licensed under the **GNU General Public License v2.0**.  
See <https://www.gnu.org/licenses/old-licenses/gpl-2.0.en.html> for full terms.

