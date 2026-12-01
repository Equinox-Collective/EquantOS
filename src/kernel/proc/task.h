// src/kernel/proc/task.h - Thread & Process Control Block with POSIX Support
#ifndef TASK_H
#define TASK_H

#include <stdint.h>
#include <stdbool.h>
#include "../core/gen/cpu.h"

#define MAX_OPEN_FILES 128
#define NUM_PRIORITIES 32
#define NSIG           64

// Priority Levels
#define PRIO_REALTIME    0
#define PRIO_INTERACTIVE 8
#define PRIO_NORMAL      16
#define PRIO_BACKGROUND  24

struct vfs_node;

typedef enum {
    TASK_STATE_RUNNABLE,
    TASK_STATE_SLEEPING,
    TASK_STATE_BLOCKED,
    TASK_STATE_ZOMBIE
} task_state_t;

typedef struct sigaction_info {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
} sigaction_info_t;

typedef struct process {
    uint64_t pid;
    uint64_t parent_pid;
    uint64_t pgid;
    uint64_t cr3;
    bool vm_shared;             // cr3 is borrowed from the parent (CLONE_VM without CLONE_THREAD: vfork/posix_spawn)
    uint64_t brk;
    char cwd[256];

    // File Descriptor Table with individual seek offsets and open flags
    struct vfs_node *files[MAX_OPEN_FILES];
    uint64_t file_offsets[MAX_OPEN_FILES];
    uint32_t file_flags[MAX_OPEN_FILES];

    // POSIX Controlling Terminal (PTY slave or console)
    struct vfs_node *controlling_tty;

    // POSIX Security & Permissions
    uint32_t uid;
    uint32_t gid;
    uint32_t euid;
    uint32_t egid;
    uint32_t umask;

    // Signal Dispatching Table
    sigaction_info_t sigactions[NSIG];
    uint64_t sigmask;
    uint64_t sigpending;

    // Thread & Exit Synchronization
    uint64_t clear_child_tid;
    int exit_code;
    bool exited;
    struct task *wait_parent;

    // CPU Accounting (Ticks)
    uint64_t utime;
    uint64_t stime;

    // Executable identity exported through /proc/<pid>/{exe,cmdline,comm,stat}
    char exe_path[128];
    char cmdline[256];          // argv joined with NUL separators, like Linux
    uint32_t cmdline_len;
} process_t;

// In src/kernel/proc/task.h:
typedef struct task {
    uint64_t rsp;               // offset 0 (ASM context switch)
    uint64_t kstack_at_bottom;  // offset 8
    uint64_t id;                // offset 16 (TID)
    task_state_t state;
    bool running;
    
    uint8_t priority;
    uint64_t time_slice;
    uint64_t sleep_until;
    uint64_t fs_base;
    uint64_t gs_base;
    
    // Per-thread Futex and TID termination tracking (Required for pthread_join)
    uint64_t futex_addr;
    uint64_t clear_child_tid;
    struct task *futex_next;

    // Dedicated Sleep queue link
    struct task *sleep_next;

    process_t *process;
    uint64_t sigpending;
    uint64_t sigmask;
    uint64_t saved_sigmask;
    bool has_saved_sigmask;

    uint8_t fpu_state[2816] __attribute__((aligned(64)));

    struct task *sched_next;
    struct task *sched_prev;
    struct task *next;
    struct task *prev;
} task_t;

#define task_fpu_area(t) ((void*)(((uintptr_t)((t)->fpu_state) + 63) & ~63ULL))

extern task_t *current_task;
extern task_t *task_list;
extern uint64_t next_pid;

void task_init(void);
void task_create(void (*entry)(), uint64_t arg1, uint64_t arg2);
void task_init_fpu(task_t *task);
void yield(void);
void process_set_exec_info(process_t *proc, const char *path, int argc, char **argv);
process_t *process_find(uint64_t pid);

#endif // TASK_H