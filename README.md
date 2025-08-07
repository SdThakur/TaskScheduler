Project 2 - Task Scheduler with Priority and Resource Constraints

Contact Name : Satya thakur Student Id : UW61778 Email address : UW61778@UMBC.EDU

This project is divided into two parts which are: 
1. user_space implementation  -  A user-space implementation of a priority-based task scheduler with deadlock detection and resource management
2. kernel_space implementation which implements a priority-based task scheduler in the Linux kernel space with resource management capabilities. The scheduler handles tasks with different priorities (HIGH, MEDIUM, LOW) and manages system resources to prevent deadlocks and ensure fair execution.


User Space features

- **Priority Queues**: High/Medium/Low priority task queues
- **Deadlock Detection**: Automatic detection and resolution
- **Resource Management**: Track resource allocation
- **Aging Mechanism**: Prevent task starvation
- **Thread-safe**: Proper synchronization with mutexes
- **Producer-Consumer**: Fizing of producer consumer problem by using deadlock detection

  ## Prerequisites
  - Linux environment
  - GCC compiler
  - POSIX threads library
  - GNU Make
 
   How it works:
  1. Go to user_space directory
  2. Compile : make
  3. And then run scheduler : ./scheduler

Kernel Space fetures 

  - Priority-based scheduling- with three priority levels
  - Resource management- with deadlock detection
  - Task aging- to prevent starvation
  - Concurrent task handling- with proper synchronization
  - System call interface- for user-space interaction
  - Comprehensive testing framework

  **System Calls**: 
  The module provides these system calls:
    add_task - Add a new task to the scheduler
      Parameters: priority, duration, resources array, resource count
      Returns: task ID or error
  
  schedule_tasks - Start the scheduler
    Returns: 0 on success or error code
    
  acquire_resources - Request resources for a task
    Parameters: resources array, resource count
    Returns: 0 on success or error code
  
  release_resources - Release held resources
    Parameters: resources array, resource count
    Returns: 0 on success or error code

  **Build Steps**
    Go into new Linux version
    Compile kernel module : make
    Either compile the test program by using provided Makefile or by using "gcc -o kernel_test kernel_tests.c"
    Run tests : ./kernel_test

**Testing **
It verifies: System call interface, Invalid input handling, Concurrent access, Deadlock detection, Resource exhaustion, Priority execution order

To run all the above tests use : ./kernel_tests

License
  GNU General Public License v2.0

  
