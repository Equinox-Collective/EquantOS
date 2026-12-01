// src/kernel/proc/syscall.c - Native x86_64 Linux System Call Dispatcher
#include "syscall.h"

// Syscall tracing to COM1 is compiled in but off; "kdiag strace <pid>" turns it on
// for one process ("kdiag strace all" for every process, "kdiag strace 0" off)
#define STRACE_DEBUG_ENABLED 1
static uint64_t strace_pid = 0;
#define STRACE_ALL ((uint64_t)-1)

static void strace_log(const char *fmt, ...) {
#if STRACE_DEBUG_ENABLED
    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    serial_puts(COM1, buf);
#else
    (void)fmt;
#endif
}

__attribute__((aligned(16))) uint64_t syscall_user_rsp = 0;

// True when CPU supports SYSCALL/SYSRET and the fast path is enabled.
// int 0x80 / int 0x81 remain as legacy fallback regardless of this flag.
bool g_syscall_sysret_enabled = false;

// Probe that [uaddr, uaddr+4) is mapped WRITABLE user memory in the current
// task's address space. Never faults: rejects non-canonical/kernel addresses
// and walks the tables manually (handles 2MB huge pages, honors PRESENT and
// WRITABLE, rejects read-only/COW pages whose write would #PF in Ring 0).
// All direct kernel writes to user pointers (exit CLONE_CHILD_CLEARTID,
// clone SETTID, futex) must go through this first.
static bool user_u32_writable(const uint32_t *uaddr) {
    uint64_t addr = (uint64_t)uaddr;
    if (addr > 0x00007FFFFFFFFFFFULL - 3) return false;
    if (!current_task || !current_task->process) return false;
    page_table_t *pml4 = (page_table_t *)VIRT(current_task->process->cr3);

    uint64_t e = pml4[(addr >> 39) & 0x1FF];
    if (!(e & PTE_PRESENT)) return false;
    page_table_t *pdpt = (page_table_t *)VIRT(e & PTE_ADDR_MASK);

    e = pdpt[(addr >> 30) & 0x1FF];
    if (!(e & PTE_PRESENT)) return false;
    page_table_t *pd = (page_table_t *)VIRT(e & PTE_ADDR_MASK);

    e = pd[(addr >> 21) & 0x1FF];
    if (!(e & PTE_PRESENT)) return false;
    if (e & PTE_HUGE) return (e & PTE_WRITABLE) != 0; // 2MB page
    page_table_t *pt = (page_table_t *)VIRT(e & PTE_ADDR_MASK);

    e = pt[(addr >> 12) & 0x1FF];
    if (!(e & PTE_PRESENT) || !(e & PTE_WRITABLE)) return false;
    return true;
}

extern void syscall_entry_asm(void);
extern uint64_t pmm_get_total_memory(void);
extern uint64_t pmm_get_used_memory(void);
extern uint64_t total_pages;
extern size_t used_memory;

static uint64_t mmap_virtual_base = 0x700000000000ULL;

void linux_syscall_handler(void *regs_ptr) {
    syscall_handler(regs_ptr);
}

extern bool tty_has_char(void);

static bool tty_has_input(void) {
    return tty_has_char();
}

// ============================================================================
// Helper Functions: File Descriptors, Paths, and Buffers
// ============================================================================

static void resolve_user_path(const char *input, char *output, size_t max_len) {
    if (!input || input[0] == '\0') {
        if (current_task && current_task->process && current_task->process->cwd[0] != '\0') {
            strncpy(output, current_task->process->cwd, max_len - 1);
        } else {
            strcpy(output, "/");
        }
        output[max_len - 1] = '\0';
        return;
    }

    if (input[0] == '/') {
        strncpy(output, input, max_len - 1);
    } else {
        if (current_task && current_task->process && current_task->process->cwd[0] != '\0') {
            strncpy(output, current_task->process->cwd, max_len - 1);
        } else {
            strcpy(output, "/");
        }
        size_t cur_len = strlen(output);
        if (cur_len > 0 && output[cur_len - 1] != '/' && cur_len + 1 < max_len) {
            strcat(output, "/");
            cur_len++;
        }
        size_t remaining = (max_len > cur_len + 1) ? (max_len - cur_len - 1) : 0;
        strncpy(output + cur_len, input, remaining);
    }
    output[max_len - 1] = '\0';
}

static int alloc_fd(vfs_node_t *node, uint32_t flags) {
    if (!current_task || !current_task->process) return -EMFILE;
    for (int i = 3; i < MAX_OPEN_FILES; i++) {
        if (current_task->process->files[i] == NULL) {
            current_task->process->files[i] = node;
            if (node->refcount == 0) node->refcount = 1;
            else node->refcount++;
            current_task->process->file_offsets[i] = 0;
            current_task->process->file_flags[i] = flags;
            return i;
        }
    }
    return -EMFILE;
}

// AF_INET sockets keep (socket id + 1) in node->ptr
static int inet_sock_id(vfs_node_t *node) {
    return (node && node->ptr) ? (int)(uintptr_t)node->ptr - 1 : -1;
}

static int64_t inet_socket_read_op(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    (void)offset;
    if (!node || !node->ptr) return -EBADF;
    return sock_recvfrom(inet_sock_id(node), buffer, (uint32_t)size, NULL, NULL, 0, false);
}

static int64_t inet_socket_write_op(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    (void)offset;
    if (!node || !node->ptr) return -EBADF;
    return sock_sendto(inet_sock_id(node), buffer, (uint32_t)size, NULL, NULL, false);
}

static void inet_socket_close_op(vfs_node_t *node) {
    if (node && node->ptr) {
        sock_close(inet_sock_id(node));
        node->ptr = NULL;
    }
}

static vfs_file_operations_t inet_socket_vfs_ops = {
    .read    = inet_socket_read_op,
    .write   = inet_socket_write_op,
    .open    = NULL,
    .close   = inet_socket_close_op,
    .readdir = NULL,
    .finddir = NULL,
    .create  = NULL,
    .ioctl   = NULL,
    .mmap    = NULL
};

// ============================================================================
// 1. File Descriptor & I/O Handlers
// ============================================================================
static void reap_orphan_zombies(void);
static void process_terminate_task(task_t *task, int code);
static int64_t sys_exit_handler(int code);

int64_t sys_kill_handler(int pid, int sig) {
    if (sig < 0 || sig >= NSIG) return -EINVAL;
    extern task_t *task_list;
    reap_orphan_zombies();
    if (!task_list) return -ESRCH;

    task_t *curr = task_list;
    bool found = false;
    bool kill_self = false;
    do {
        task_t *next = curr->next;
        bool matches = false;
        if (curr->process) {
            if (pid > 0 && (int)curr->process->pid == pid) matches = true;
            else if (pid == 0 && curr->process->pgid == current_task->process->pgid) matches = true;
            else if (pid < -1 && (int)curr->process->pgid == -pid) matches = true;
            else if (pid == -1) matches = true;
        }

        if (curr->process && curr->state != TASK_STATE_ZOMBIE && matches) {
            found = true;
            if (sig == SIGKILL || sig == SIGTERM) {
                if (curr == current_task) {
                    kill_self = true; // finish everyone else first
                } else {
                    process_terminate_task(curr, 128 + sig);
                }
            } else if (sig == SIGINT || sig == SIGQUIT) {
                if (curr->process->sigactions[sig - 1].handler == 1 /* SIG_IGN */) {
                    // Ignored
                } else if (curr->process->sigactions[sig - 1].handler > 1) {
                    curr->process->sigpending |= (1ULL << (sig - 1));
                    if (curr->state == TASK_STATE_BLOCKED || curr->state == TASK_STATE_SLEEPING) {
                        sched_unblock(curr);
                    }
                } else {
                    if (curr == current_task) kill_self = true;
                    else process_terminate_task(curr, 128 + sig);
                }
            } else if (sig == SIGWINCH) {
                if (curr->process->sigactions[sig - 1].handler > 1) {
                    curr->process->sigpending |= (1ULL << (sig - 1));
                    if (curr->state == TASK_STATE_BLOCKED || curr->state == TASK_STATE_SLEEPING) {
                        sched_unblock(curr);
                    }
                }
            } else if (sig == SIGSTOP || sig == SIGTSTP) {
                sched_block(curr);
            } else if (sig == SIGCONT) {
                sched_unblock(curr);
            }
        }
        curr = next;
    } while (curr && curr != task_list);

    if (kill_self) sys_exit_handler(128 + sig);
    return found ? 0 : -ESRCH;
}

static inline bool validate_user_memory(const void *addr, size_t size, bool writeable) {
    (void)writeable;
    if (!addr) return false;
    uintptr_t uaddr = (uintptr_t)addr;

    // 1. Guard against 64-bit integer wraparound overflow
    if (uaddr + size < uaddr) {
        return false;
    }

    // 2. Strict canonical user space boundary check (Strictly below 128TB limit)
    if ((uaddr + size) > 0x00007FFFFFFFFFFFULL) {
        return false;
    }

    return true;
}

static int64_t sys_read_handler(int fd, void *buf, size_t count) {
    if (count == 0) return 0;
    if (!validate_user_memory(buf, count, true)) return -EFAULT;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (!node || !node->ops) return -EBADF;

    bool nonblock = (current_task->process->file_flags[fd] & O_NONBLOCK) != 0;

    // Fast-path: AF_UNIX sockets with explicit non-blocking awareness
    if (node->ops == &unix_socket_vfs_ops && node->ptr) {
        return unix_socket_read((unix_socket_t *)node->ptr, buf, count, nonblock);
    }
    if (node->ops == &inet_socket_vfs_ops && node->ptr) {
        return sock_recvfrom(inet_sock_id(node), buf, (uint32_t)count, NULL, NULL, 0, nonblock);
    }
    if (node->ops == &eventfd_vfs_ops) {
        return eventfd_read(node, buf, count, nonblock);
    }

    // Only a real terminal waits for keyboard input; a redirected stdin (pipe, file) reads directly
    bool is_tty_input = strncmp(node->name, "tty", 3) == 0;

    if (is_tty_input) {
        if (nonblock) {
            if (!tty_has_input()) {
                return -EAGAIN;
            }
        } else {
            // Sleep 8ms instead of burning 100% CPU in a tight yield loop
            while (!tty_has_input()) {
                sched_make_sleep(current_task, tick + 2);
                sched_yield();
            }
        }
    }

    if (!node->ops->read) return -EBADF;
    uint64_t offset = current_task->process->file_offsets[fd];
    int64_t bytes = vfs_read(node, offset, count, (uint8_t *)buf);
    
    if (bytes > 0) {
        current_task->process->file_offsets[fd] += bytes;
    }
    return bytes;
}

static int64_t sys_write_handler(int fd, const void *user_buf, size_t count) {
    if (count == 0) return 0;
    if (!validate_user_memory(user_buf, count, false)) return -EFAULT;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (!node || !node->ops) return -EBADF;

    bool nonblock = (current_task->process->file_flags[fd] & O_NONBLOCK) != 0;

    // Fast-path: AF_UNIX sockets
    if (node->ops == &unix_socket_vfs_ops && node->ptr) {
        return unix_socket_write((unix_socket_t *)node->ptr, user_buf, count, nonblock);
    }
    if (node->ops == &inet_socket_vfs_ops && node->ptr) {
        return sock_sendto(inet_sock_id(node), user_buf, (uint32_t)count, NULL, NULL, nonblock);
    }
    if (node->ops == &eventfd_vfs_ops) {
        return eventfd_write(node, user_buf, count, nonblock);
    }
    if (node->ops == &ac97_dsp_fops) {
        return ac97_dsp_write(user_buf, count, nonblock);
    }

    if (!node->ops->write) return -EBADF;

    uint64_t offset = current_task->process->file_offsets[fd];
    if (current_task->process->file_flags[fd] & O_APPEND) {
        offset = node->length;
    }

    int64_t bytes = vfs_write(node, offset, count, (uint8_t *)user_buf);
    if (bytes > 0) {
        current_task->process->file_offsets[fd] = offset + bytes;
    }
    return bytes;
}

static int64_t sys_lseek_handler(int fd, int64_t offset, int whence) {
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (!node) return -EBADF;

    int64_t new_offset = 0;
    switch (whence) {
        case SEEK_SET: new_offset = offset; break;
        case SEEK_CUR: new_offset = (int64_t)current_task->process->file_offsets[fd] + offset; break;
        case SEEK_END: new_offset = (int64_t)node->length + offset; break;
        default: return -EINVAL;
    }

    if (new_offset < 0) return -EINVAL;
    current_task->process->file_offsets[fd] = (uint64_t)new_offset;
    return new_offset;
}

static int64_t sys_pread64_handler(int fd, void *buf, size_t count, int64_t offset) {
    if (count == 0) return 0;
    if (!buf || offset < 0) return -EINVAL;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (!node) return -EBADF;

    return vfs_read(node, (uint64_t)offset, count, (uint8_t *)buf);
}

static int64_t sys_pwrite64_handler(int fd, const void *buf, size_t count, int64_t offset) {
    if (count == 0) return 0;
    if (!buf || offset < 0) return -EINVAL;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (!node) return -EBADF;

    return vfs_write(node, (uint64_t)offset, count, (uint8_t *)buf);
}

static int64_t sys_readv_handler(int fd, const struct iovec *iov, int iovcnt) {
    if (!iov || iovcnt <= 0) return -EINVAL;
    int64_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_base && iov[i].iov_len > 0) {
            int64_t ret = sys_read_handler(fd, iov[i].iov_base, iov[i].iov_len);
            if (ret < 0) return (total > 0) ? total : ret;
            total += ret;
        }
    }
    return total;
}

static int64_t sys_writev_handler(int fd, const struct iovec *iov, int iovcnt) {
    if (!iov || iovcnt <= 0) return -EINVAL;
    int64_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_base && iov[i].iov_len > 0) {
            int64_t ret = sys_write_handler(fd, iov[i].iov_base, iov[i].iov_len);
            if (ret < 0) return (total > 0) ? total : ret;
            total += ret;
        }
    }
    return total;
}


static int64_t sys_close_handler(int fd) {
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (!node) return -EBADF;

    current_task->process->files[fd] = NULL;
    current_task->process->file_offsets[fd] = 0;
    current_task->process->file_flags[fd] = 0;

    // FreeBSD style: drop reference. Free memory strictly when last descriptor closes!
    if (node->refcount > 1) {
        node->refcount--;
        return 0;
    }

    node->refcount = 0;
    vfs_close(node);
    return 0;
}

static int64_t sys_openat_handler(int dirfd, const char *pathname, int flags, int mode) {
    (void)dirfd;
    if (!pathname) return -EFAULT;

    char resolved[256];
    resolve_user_path(pathname, resolved, sizeof(resolved));

    if (strcmp(resolved, "/dev/ptmx") == 0 || strcmp(resolved, "/dev/pts/ptmx") == 0) {
        vfs_node_t *master_node = pty_create_master_node();
        if (!master_node) return -ENOSPC;
        return alloc_fd(master_node, (uint32_t)flags);
    }

    if (strcmp(resolved, "/dev/tty") == 0) {
        if (current_task && current_task->process && current_task->process->controlling_tty) {
            vfs_node_t *ctty = current_task->process->controlling_tty;
            if (ctty->ops && ctty->ops->open) {
                ctty->ops->open(ctty);
            }
            return alloc_fd(ctty, (uint32_t)flags);
        }
    }

    vfs_node_t *node = vfs_open(resolved, 0);
    if (node && (flags & O_CREAT) && (flags & O_EXCL)) {
        return -EEXIST;
    }

    if (!node && (flags & O_CREAT)) {
        char parent_path[256];
        char filename_buf[128];

        const char *last_slash = strrchr(resolved, '/');
        if (last_slash) {
            if (last_slash == resolved) {
                strcpy(parent_path, "/");
                strncpy(filename_buf, last_slash + 1, sizeof(filename_buf) - 1);
            } else {
                size_t plen = (size_t)(last_slash - resolved);
                strncpy(parent_path, resolved, plen);
                parent_path[plen] = '\0';
                strncpy(filename_buf, last_slash + 1, sizeof(filename_buf) - 1);
            }
        } else {
            strcpy(parent_path, "/");
            strncpy(filename_buf, resolved, sizeof(filename_buf) - 1);
        }
        filename_buf[sizeof(filename_buf) - 1] = '\0';

        vfs_node_t *parent_dir = vfs_open(parent_path[0] == '\0' ? "/" : parent_path, 0);
        if (parent_dir) {
            node = vfs_create(parent_dir, filename_buf, FS_FILE);
            if (node) {
                node->permissions = (uint32_t)(mode & 0777);
            }
        }
    }

    if (!node) return -ENOENT;

    if ((flags & O_DIRECTORY) && !(node->flags & FS_DIRECTORY)) {
        return -ENOTDIR;
    }

    if ((flags & O_TRUNC) && (flags & (O_WRONLY | O_RDWR))) {
        node->length = 0;
    }

    return alloc_fd(node, (uint32_t)flags);
}

static int64_t sys_dup_handler(int oldfd) {
    if (!current_task || !current_task->process) return -EBADF;
    if (oldfd < 0 || oldfd >= MAX_OPEN_FILES || !current_task->process->files[oldfd]) return -EBADF;

    for (int i = 3; i < MAX_OPEN_FILES; i++) {
        if (current_task->process->files[i] == NULL) {
            current_task->process->files[i] = current_task->process->files[oldfd];
            current_task->process->files[i]->refcount++;
            current_task->process->file_offsets[i] = current_task->process->file_offsets[oldfd];
            // POSIX: the duplicate never inherits FD_CLOEXEC
            current_task->process->file_flags[i] = current_task->process->file_flags[oldfd] & ~O_CLOEXEC;
            return i;
        }
    }
    return -EMFILE;
}

static int64_t sys_dup2_handler(int oldfd, int newfd) {
    if (!current_task || !current_task->process) return -EBADF;
    if (oldfd < 0 || oldfd >= MAX_OPEN_FILES || !current_task->process->files[oldfd]) return -EBADF;
    if (newfd < 0 || newfd >= MAX_OPEN_FILES) return -EBADF;
    if (oldfd == newfd) return newfd;

    if (current_task->process->files[newfd]) {
        sys_close_handler(newfd);
    }

    current_task->process->files[newfd] = current_task->process->files[oldfd];
    current_task->process->files[newfd]->refcount++;
    current_task->process->file_offsets[newfd] = current_task->process->file_offsets[oldfd];
    current_task->process->file_flags[newfd] = current_task->process->file_flags[oldfd] & ~O_CLOEXEC;
    return newfd;
}

static int64_t sys_dup3_handler(int oldfd, int newfd, int flags) {
    if (oldfd == newfd) return -EINVAL;
    int64_t ret = sys_dup2_handler(oldfd, newfd);
    if (ret >= 0 && (flags & O_CLOEXEC)) {
        current_task->process->file_flags[newfd] |= O_CLOEXEC;
    }
    return ret;
}

static int64_t sys_pipe2_handler(int *pipefd, int flags) {
    if (!pipefd) return -EFAULT;
    int res = pipe_create(pipefd);
    if (res == 0 && (flags & O_CLOEXEC)) {
        current_task->process->file_flags[pipefd[0]] |= O_CLOEXEC;
        current_task->process->file_flags[pipefd[1]] |= O_CLOEXEC;
    }
    return res;
}

static int64_t sys_fcntl_handler(int fd, int cmd, uint64_t arg) {
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES || !current_task->process->files[fd]) return -EBADF;

    switch (cmd) {
        case F_DUPFD:
        case F_DUPFD_CLOEXEC: {
            for (int i = (int)arg; i < MAX_OPEN_FILES; i++) {
                if (current_task->process->files[i] == NULL) {
                    current_task->process->files[i] = current_task->process->files[fd];
                    current_task->process->files[i]->refcount++;
                    current_task->process->file_offsets[i] = current_task->process->file_offsets[fd];
                    current_task->process->file_flags[i] = (cmd == F_DUPFD_CLOEXEC) ?
                        (current_task->process->file_flags[fd] | O_CLOEXEC) : (current_task->process->file_flags[fd] & ~O_CLOEXEC);
                    return i;
                }
            }
            return -EMFILE;
        }
        case F_GETFD:
            return (current_task->process->file_flags[fd] & O_CLOEXEC) ? 1 : 0;
        case F_SETFD:
            if (arg & 1) current_task->process->file_flags[fd] |= O_CLOEXEC;
            else current_task->process->file_flags[fd] &= ~O_CLOEXEC;
            return 0;
        case F_GETFL:
            return current_task->process->file_flags[fd];
        case F_SETFL: {
            // Only the status flags change; access mode and FD_CLOEXEC stay
            const uint32_t settable = O_APPEND | O_NONBLOCK;
            uint32_t flags = current_task->process->file_flags[fd];
            current_task->process->file_flags[fd] = (flags & ~settable) | ((uint32_t)arg & settable);
            return 0;
        }
        default:
            return -EINVAL;
    }
}

static int64_t sys_ioctl_handler(int fd, uint64_t req, void *arg) {
    req = (uint32_t)req;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];

    // Generic descriptor ioctls
    if (req == 0x5421 /* FIONBIO */ && node) {
        if (!arg) return -EFAULT;
        if (*(int *)arg) current_task->process->file_flags[fd] |= O_NONBLOCK;
        else current_task->process->file_flags[fd] &= ~O_NONBLOCK;
        return 0;
    }
    if (req == 0x541B /* FIONREAD */ && node && node->ops == &inet_socket_vfs_ops && node->ptr) {
        if (!arg) return -EFAULT;
        uint8_t probe[1];
        int64_t n = sock_recvfrom(inet_sock_id(node), probe, 1, NULL, NULL, SOCK_MSG_PEEK, true);
        *(int *)arg = (n > 0) ? (int)sock_rx_available(inet_sock_id(node)) : 0;
        return 0;
    }

    // Pass custom ioctls (PTY master/slave, /dev/fb0, etc.) to VFS node ops
    if (node && node->ops && node->ops->ioctl) {
        int res = node->ops->ioctl(node, req, arg);
        if (res != -ENOTTY) {
            return res;
        }
    }

    // Check if this fd is a terminal or console (fd 0..2 OR /dev/tty, /dev/tty0)
    bool is_tty = (fd >= 0 && fd <= 2);
    if (node && strncmp(node->name, "tty", 3) == 0) {
        is_tty = true;
    }

    if (is_tty) {
        // 1. Virtual Terminal Queries (Crucial for Xfbdev / Xorg startup!)
        if (req == VT_OPENQRY && arg) {
            *(int *)arg = 1; // Report VT 1 as free and available
            return 0;
        }
        if (req == VT_GETSTATE && arg) {
            struct { unsigned short v_active, v_signal, v_state; } *vts = arg;
            vts->v_active = 1;
            vts->v_state = 1;
            return 0;
        }
        if (req == VT_ACTIVATE || req == VT_WAITACTIVE || req == VT_SETMODE || req == VT_DISALLOCATE) {
            return 0; // VT switched successfully
        }
        if (req == KDSKBMODE) {
            // Raw modes hand the keyboard to the caller (see tty_set_kb_mode)
            tty_set_kb_mode((int)(uintptr_t)arg);
            return 0;
        }
        if (req == KDSETMODE) {
            return 0; // Graphics mode set
        }
        if (req == KDGETMODE && arg) {
            *(int *)arg = 0; // KD_TEXT
            return 0;
        }
        // Socket / Generic non-blocking control
    if (req == 0x5421 && arg) { // FIONBIO
        int on = *(int *)arg;
        if (on) current_task->process->file_flags[fd] |= O_NONBLOCK;
        else    current_task->process->file_flags[fd] &= ~O_NONBLOCK;
        return 0;
    }
        if (req == KDGKBMODE && arg) {
            *(int *)arg = tty_get_kb_mode();
            return 0;
        }
        if (req == 0x4B46) { // KDGKBENT: Xfbdev builds its keymap from these entries
            if (!arg) return -EFAULT;

            struct {
                unsigned char kb_table;
                unsigned char kb_index;
                unsigned short kb_value;
            } *kbe = arg;

            kbe->kb_value = tty_get_kb_entry(kbe->kb_table, kbe->kb_index);
            return 0;
        }
        if (req == 0x4B47) { // KDSKBENT: the keymap is fixed
            return -EINVAL;
        }
        // 2. Window Size and Process Groups
        if (req == TIOCGWINSZ && arg) {
            struct winsize *ws = (struct winsize *)arg;
            uint64_t gw = (uint64_t)term_get_glyph_width();
            uint64_t gh = (uint64_t)term_get_glyph_height();
            if (gw == 0) gw = 8;
            if (gh == 0) gh = 16;
            
            // ВАЖНО: делим на полную высоту строки с учетом межстрочного интервала!
            uint64_t lh = gh + 4; 

            ws->ws_col = (unsigned short)(term_get_fb_width() / gw);
            ws->ws_row = (unsigned short)(term_get_fb_height() / lh);
            ws->ws_xpixel = (unsigned short)term_get_fb_width();
            ws->ws_ypixel = (unsigned short)term_get_fb_height();
            return 0;
        }
        if (req == TIOCGPGRP && arg) {
            uint64_t pgid = (current_task->process->pgid) ? current_task->process->pgid : 1;
            *(int *)arg = (int)pgid;
            return 0;
        }
        if (req == TIOCSPGRP && arg) {
            int new_pgid = *(int *)arg;
            uint64_t target_pgid = (new_pgid > 0) ? (uint64_t)new_pgid : current_task->process->pid;
            current_task->process->pgid = target_pgid;
            return 0;
        }
        if (req == FIONREAD && arg) {
            *(int *)arg = tty_has_input() ? 1 : 0;
            return 0;
        }
        if (req == TCGETS && arg) {
            struct termios *tio = (struct termios *)arg;
            memset(tio, 0, sizeof(struct termios));
            tio->c_iflag = 0x4100; // Выключен IXON (Ctrl+S и Ctrl+Q больше не перехватываются терминалом!)
            tio->c_oflag = 0x0005;
            tio->c_cflag = 0x00BF;
            tio->c_lflag = 0x8A3B;
            return 0;
        }
        if (req == TCSETS || req == TCSETSW || req == TCSETSF) {
            return 0;
        }
        if (req == KDSETMODE) {
            tty_set_kd_mode((int)(uintptr_t)arg);
            return 0;
        }
        if (req == KDGETMODE && arg) {
            *(int *)arg = tty_get_kd_mode();
            return 0;
        }
        return 0;
    }

    // Pass custom ioctls (e.g. /dev/fb0) to VFS node ops
    if (node && node->ops && node->ops->ioctl) {
        return node->ops->ioctl(node, req, arg);
    }

    return -ENOTTY;
}

static int64_t sys_link_handler(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) return -EFAULT;
    char old_res[256], new_res[256];
    resolve_user_path(oldpath, old_res, sizeof(old_res));
    resolve_user_path(newpath, new_res, sizeof(new_res));

    vfs_node_t *old_node = vfs_open(old_res, 0);
    if (!old_node) return -ENOENT;

    char parent_path[256];
    strncpy(parent_path, new_res, sizeof(parent_path) - 1);
    parent_path[sizeof(parent_path) - 1] = '\0';
    char *filename = parent_path;

    char *last_slash = strrchr(parent_path, '/');
    if (last_slash) {
        if (last_slash == parent_path) {
            filename = last_slash + 1;
            parent_path[1] = '\0';
        } else {
            *last_slash = '\0';
            filename = last_slash + 1;
        }
    }

    vfs_node_t *parent_dir = vfs_open(parent_path[0] == '\0' ? "/" : parent_path, 0);
    if (!parent_dir) return -ENOENT;

    vfs_node_t *new_node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!new_node) return -ENOMEM;
    memcpy(new_node, old_node, sizeof(vfs_node_t));
    strncpy(new_node->name, filename, sizeof(new_node->name) - 1);
    new_node->parent = parent_dir;
    new_node->next = NULL;

    if (!parent_dir->children) {
        parent_dir->children = new_node;
    } else {
        vfs_node_t *curr = parent_dir->children;
        while (curr->next) curr = curr->next;
        curr->next = new_node;
    }

    return 0;
}
// ============================================================================
// 2. Filesystem Metadata & Directory Navigation
// ============================================================================

static void fill_linux_stat(vfs_node_t *node, struct linux_stat *statbuf) {
    memset(statbuf, 0, sizeof(struct linux_stat));
    statbuf->st_dev = 1;
    statbuf->st_ino = node->inode ? node->inode : 1;
    statbuf->st_nlink = 1;
    statbuf->st_uid = 0;
    statbuf->st_gid = 0;
    statbuf->st_size = node->length;
    statbuf->st_blksize = 4096;
    statbuf->st_blocks = (node->length + 511) / 512;

    if (node->flags & FS_DIRECTORY) {
        statbuf->st_mode = S_IFDIR | 0755;
    } else if (node->flags & FS_SOCKET) {
        statbuf->st_mode = S_IFSOCK | 0777; // Will show 's' in ls -la!
    } else {
        statbuf->st_mode = S_IFREG | 0777;
    }

    uint64_t cur_sec = tick / 100;
    statbuf->st_atim.tv_sec = cur_sec;
    statbuf->st_mtim.tv_sec = cur_sec;
    statbuf->st_ctim.tv_sec = cur_sec;
}

static int64_t sys_stat_handler(const char *pathname, struct linux_stat *statbuf) {
    if (!pathname || !statbuf) return -EFAULT;
    char resolved[256];
    resolve_user_path(pathname, resolved, sizeof(resolved));

    vfs_node_t *node = vfs_open(resolved, 0);
    if (!node) return -ENOENT;

    fill_linux_stat(node, statbuf);
    return 0;
}

static int64_t sys_fstat_handler(int fd, struct linux_stat *statbuf) {
    if (!statbuf) return -EFAULT;

    if (fd >= 0 && fd <= 2) {
        memset(statbuf, 0, sizeof(struct linux_stat));
        statbuf->st_mode = S_IFCHR | 0666;
        statbuf->st_rdev = 0x0501;
        statbuf->st_blksize = 4096;
        // Same identity as stat() on the node, so ttyname() can match /proc/self/fd/N
        vfs_node_t *std_node = (current_task && current_task->process) ? current_task->process->files[fd] : NULL;
        if (std_node) {
            statbuf->st_dev = 1;
            statbuf->st_ino = std_node->inode ? std_node->inode : 1;
        }
        return 0;
    }

    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (!node) return -EBADF;

    fill_linux_stat(node, statbuf);
    return 0;
}

static int64_t sys_access_handler(const char *pathname, int mode) {
    (void)mode;
    if (!pathname) return -EFAULT;
    char resolved[256];
    resolve_user_path(pathname, resolved, sizeof(resolved));
    vfs_node_t *node = vfs_open(resolved, 0);
    if (!node) return -ENOENT;
    return 0;
}

static int64_t sys_getcwd_handler(char *buf, size_t size) {
    if (!buf || size == 0) return -EINVAL;
    const char *cwd = (current_task && current_task->process && current_task->process->cwd[0] != '\0')
                      ? current_task->process->cwd : "/";
    size_t len = strlen(cwd) + 1;
    if (size < len) return -ERANGE;
    memcpy(buf, cwd, len);
    return (int64_t)len;
}

static int64_t sys_chdir_handler(const char *path) {
    if (!path) return -EFAULT;
    char resolved[256];
    resolve_user_path(path, resolved, sizeof(resolved));

    vfs_node_t *node = vfs_open(resolved, 0);
    if (!node || !(node->flags & FS_DIRECTORY)) return -ENOENT;

    if (current_task && current_task->process) {
        strncpy(current_task->process->cwd, resolved, sizeof(current_task->process->cwd) - 1);
        current_task->process->cwd[sizeof(current_task->process->cwd) - 1] = '\0';
    }
    return 0;
}

static int64_t sys_mkdirat_handler(int dirfd, const char *pathname, int mode) {
    (void)dirfd;
    if (!pathname) return -EFAULT;

    char resolved[256];
    resolve_user_path(pathname, resolved, sizeof(resolved));

    // Remove any trailing slashes
    size_t rlen = strlen(resolved);
    while (rlen > 1 && resolved[rlen - 1] == '/') {
        resolved[--rlen] = '\0';
    }

    // If target directory already exists, return 0 (POSIX requirement for mkdir -p)
    vfs_node_t *existing = vfs_open(resolved, 0);
    if (existing) {
        if (existing->flags & FS_DIRECTORY) return 0;
        return -EEXIST;
    }

    char parent_path[256];
    char name_buf[128];

    const char *last_slash = strrchr(resolved, '/');
    if (last_slash) {
        if (last_slash == resolved) {
            strcpy(parent_path, "/");
            strncpy(name_buf, last_slash + 1, sizeof(name_buf) - 1);
        } else {
            size_t plen = (size_t)(last_slash - resolved);
            strncpy(parent_path, resolved, plen);
            parent_path[plen] = '\0';
            strncpy(name_buf, last_slash + 1, sizeof(name_buf) - 1);
        }
    } else {
        strcpy(parent_path, "/");
        strncpy(name_buf, resolved, sizeof(name_buf) - 1);
    }
    name_buf[sizeof(name_buf) - 1] = '\0';

    vfs_node_t *parent = vfs_open(parent_path[0] == '\0' ? "/" : parent_path, 0);
    if (!parent) return -ENOENT;

    vfs_node_t *created = vfs_create(parent, name_buf, FS_DIRECTORY | (mode ? mode : 0755));
    return created ? 0 : -EIO;
}

static int64_t sys_unlinkat_handler(int dirfd, const char *pathname, int flags) {
    (void)dirfd; (void)flags;
    if (!pathname) return -EFAULT;
    char resolved[256];
    resolve_user_path(pathname, resolved, sizeof(resolved));

    vfs_node_t *node = vfs_open(resolved, 0);
    if (!node) return -ENOENT;

    if (node->parent && node->parent->children) {
        vfs_node_t *curr = node->parent->children;
        vfs_node_t *prev = NULL;
        while (curr) {
            if (curr == node) {
                if (prev) prev->next = curr->next;
                else node->parent->children = curr->next;
                kfree(node);
                return 0;
            }
            prev = curr;
            curr = curr->next;
        }
    }
    return 0;
}

static int64_t sys_renameat_handler(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    (void)olddirfd; (void)newdirfd;
    if (!oldpath || !newpath) return -EFAULT;
    char old_res[256], new_res[256];
    resolve_user_path(oldpath, old_res, sizeof(old_res));
    resolve_user_path(newpath, new_res, sizeof(new_res));

    vfs_node_t *old_node = vfs_open(old_res, 0);
    if (!old_node) return -ENOENT;

    const char *new_name = strrchr(new_res, '/');
    new_name = new_name ? new_name + 1 : new_res;
    strncpy(old_node->name, new_name, sizeof(old_node->name) - 1);
    return 0;
}

static int64_t sys_getdents64_handler(int fd, void *dirp, size_t count) {
    if (!dirp || count == 0) return -EINVAL;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;

    vfs_node_t *dir = current_task->process->files[fd];
    if (!dir || !(dir->flags & FS_DIRECTORY)) return -ENOTDIR;

    uint8_t *out_buf = (uint8_t *)dirp;
    size_t written = 0;
    uint32_t idx = (uint32_t)current_task->process->file_offsets[fd];

    vfs_node_t *child = NULL;
    while ((child = vfs_readdir(dir, idx)) != NULL) {
        size_t name_len = strlen(child->name);
        size_t rec_len = (19 + name_len + 1 + 7) & ~7;

        if (written + rec_len > count) break;

        struct linux_dirent64 *d = (struct linux_dirent64 *)(out_buf + written);
        d->d_ino = child->inode ? child->inode : (idx + 1);
        d->d_off = idx + 1;
        d->d_reclen = (unsigned short)rec_len;
        
        // 4 = Directory (d), 12 = Socket (s), 8 = Regular file (-)
        d->d_type = (child->flags & FS_DIRECTORY) ? 4 : ((child->flags & FS_SOCKET) ? 12 : 8);
        
        memcpy(d->d_name, child->name, name_len + 1);

        written += rec_len;
        idx++;
    }

    current_task->process->file_offsets[fd] = idx;
    return (int64_t)written;
}

static int64_t sys_umask_handler(int mask) {
    if (!current_task || !current_task->process) return 022;
    uint32_t old_mask = current_task->process->umask;
    current_task->process->umask = (uint32_t)(mask & 0777);
    return old_mask;
}

static int64_t sys_chmod_handler(const char *path, int mode) {
    if (!path) return -EFAULT;
    char resolved[256];
    resolve_user_path(path, resolved, sizeof(resolved));
    vfs_node_t *node = vfs_open(resolved, 0);
    if (!node) return -ENOENT;
    node->permissions = (uint32_t)mode;
    return 0;
}

static int64_t sys_chown_handler(const char *path, int uid, int gid) {
    (void)uid; (void)gid;
    if (!path) return -EFAULT;
    char resolved[256];
    resolve_user_path(path, resolved, sizeof(resolved));
    vfs_node_t *node = vfs_open(resolved, 0);
    if (!node) return -ENOENT;
    return 0;
}

static int64_t sys_truncate_handler(const char *path, int64_t length) {
    if (!path || length < 0) return -EINVAL;
    char resolved[256];
    resolve_user_path(path, resolved, sizeof(resolved));
    vfs_node_t *node = vfs_open(resolved, 0);
    if (!node) return -ENOENT;
    node->length = (uint64_t)length;
    return 0;
}

static int64_t sys_ftruncate_handler(int fd, int64_t length) {
    if (length < 0) return -EINVAL;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -EBADF;
    vfs_node_t *node = current_task->process->files[fd];
    if (!node) return -EBADF;
    node->length = (uint64_t)length;
    return 0;
}

// ============================================================================
// 3. Memory Subsystem Handlers (Paging, Heap, Mmap)
// ============================================================================

static int64_t sys_brk_handler(uint64_t new_brk) {
    if (!current_task || !current_task->process) return 0;
    uint64_t old_brk = current_task->process->brk;
    if (new_brk == 0) return old_brk;

    if (new_brk <= old_brk) {
        current_task->process->brk = new_brk;
        return new_brk;
    }

    page_table_t *pml4 = (page_table_t *)VIRT(current_task->process->cr3);
    uint64_t start_page = (old_brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint64_t end_page = (new_brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    for (uint64_t addr = start_page; addr < end_page; addr += PAGE_SIZE) {
        if (vmm_get_phys(pml4, addr) != 0) continue;
        void *phys = pmm_alloc();
        if (!phys) return old_brk;
        memset((void *)VIRT((uint64_t)phys), 0, PAGE_SIZE);
        vmm_map(pml4, addr, (uint64_t)phys, PTE_PRESENT | PTE_WRITABLE | PTE_USER);
    }

    current_task->process->brk = new_brk;
    return new_brk;
}

static int64_t sys_mmap_handler(uint64_t addr, size_t length, int prot, int flags, int fd, int64_t offset) {
    if (length == 0) return -EINVAL;
    if (offset < 0 || (offset & (PAGE_SIZE - 1)) != 0) return -EINVAL;

    size_t page_count = (length + PAGE_SIZE - 1) / PAGE_SIZE;
    size_t aligned_len = page_count * PAGE_SIZE;

    uint64_t virt_addr = addr;
    if (virt_addr == 0 || !(flags & MAP_FIXED)) {
        virt_addr = mmap_virtual_base;
        mmap_virtual_base += aligned_len;
    }

    if (!current_task || !current_task->process) return -EINVAL;
    page_table_t *pml4 = (page_table_t *)VIRT(current_task->process->cr3);

    // CASE 1: Device Memory Mapping (e.g. /dev/fb0 via MAP_SHARED)
    if (fd >= 0 && fd < MAX_OPEN_FILES && current_task->process->files[fd]) {
        vfs_node_t *node = current_task->process->files[fd];
        if (node->ops && node->ops->mmap) {
            return node->ops->mmap(node, virt_addr, aligned_len, prot, flags, offset);
        }
    }

    // CASE 2: Anonymous Memory Mapping (MAP_ANONYMOUS)
    if (flags & MAP_ANONYMOUS) {
        for (size_t i = 0; i < page_count; i++) {
            void *phys = pmm_alloc();
            if (!phys) {
                strace_log("[MMAP] ENOMEM on anon mmap len=0x%llx (free_pages=%llu)\n", (unsigned long long)length, (unsigned long long)pmm_get_free_pages());
                return -ENOMEM;
            }
            memset((void *)VIRT((uint64_t)phys), 0, PAGE_SIZE);

            uint64_t pte_flags = PTE_PRESENT | PTE_USER;
            if (prot & PROT_WRITE) pte_flags |= PTE_WRITABLE;

            vmm_map(pml4, virt_addr + (i * PAGE_SIZE), (uint64_t)phys, pte_flags);
        }
        return (int64_t)virt_addr;
    }

    // CASE 3: Regular File Mapping (MAP_PRIVATE or MAP_SHARED with file node)
    if (fd >= 0 && fd < MAX_OPEN_FILES && current_task->process->files[fd]) {
        vfs_node_t *node = current_task->process->files[fd];
        for (size_t i = 0; i < page_count; i++) {
            void *phys = pmm_alloc();
            if (!phys) {
                strace_log("[MMAP] ENOMEM on anon mmap len=0x%llx (free_pages=%llu)\n", (unsigned long long)length, (unsigned long long)pmm_get_free_pages());
                return -ENOMEM;
            }
            memset((void *)VIRT((uint64_t)phys), 0, PAGE_SIZE);

            uint64_t file_pos = (uint64_t)offset + (i * PAGE_SIZE);
            if (file_pos < node->length) {
                uint64_t chunk = (node->length - file_pos > PAGE_SIZE) ? PAGE_SIZE : (node->length - file_pos);
                vfs_read(node, file_pos, chunk, (uint8_t *)VIRT((uint64_t)phys));
            }

            uint64_t pte_flags = PTE_PRESENT | PTE_USER;
            if (prot & PROT_WRITE) pte_flags |= PTE_WRITABLE;

            vmm_map(pml4, virt_addr + (i * PAGE_SIZE), (uint64_t)phys, pte_flags);
        }
        return (int64_t)virt_addr;
    }

    strace_log("[MMAP] EINVAL addr=0x%llx len=0x%llx prot=0x%x flags=0x%x fd=%d off=0x%llx\n",
               (unsigned long long)addr, (unsigned long long)length, prot, flags, fd, (unsigned long long)offset);
    return -EINVAL;
}

static int64_t sys_munmap_handler(uint64_t addr, size_t length) {
    if (length == 0 || (addr & (PAGE_SIZE - 1)) != 0) return -EINVAL;
    if (!current_task || !current_task->process) return -EINVAL;

    page_table_t *pml4 = (page_table_t *)VIRT(current_task->process->cr3);
    size_t page_count = (length + PAGE_SIZE - 1) / PAGE_SIZE;

    for (size_t i = 0; i < page_count; i++) {
        uint64_t virt = addr + (i * PAGE_SIZE);
        uint64_t phys = vmm_get_phys(pml4, virt);
        if (phys) {
            pmm_free((void *)(phys & ~0xFFFULL));
            vmm_unmap(pml4, virt);
        }
    }
    return 0;
}

static int64_t sys_mprotect_handler(uint64_t addr, size_t len, int prot) {
    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    if (!current_task || !current_task->process) return -EINVAL;
    if (len == 0) return 0;

    // musl maps thread stacks PROT_NONE and opens them up with mprotect()
    page_table_t *pml4 = (page_table_t *)VIRT(current_task->process->cr3);
    uint64_t end = (addr + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    bool user = (prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) != 0;
    bool writable = (prot & PROT_WRITE) != 0;
    for (uint64_t page = addr; page < end; page += PAGE_SIZE) {
        vmm_protect(pml4, page, user, writable);
    }
    return 0;
}

static int64_t sys_mremap_handler(uint64_t old_address, size_t old_size, size_t new_size, int flags) {
    (void)flags;
    if (new_size == 0) return -EINVAL;
    if ((old_address & (PAGE_SIZE - 1)) != 0) return -EINVAL;

    // Shrinking mapping
    if (new_size <= old_size) {
        size_t excess = old_size - new_size;
        if (excess >= PAGE_SIZE) {
            sys_munmap_handler(old_address + new_size, excess);
        }
        return (int64_t)old_address;
    }

    // Expanding mapping with relocation
    int64_t new_addr = sys_mmap_handler(0, new_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (new_addr < 0) return new_addr;

    if (old_address && old_size) {
        size_t copy_len = old_size;
        memcpy((void *)new_addr, (void *)old_address, copy_len);
        sys_munmap_handler(old_address, old_size);
    }

    return new_addr;
}

// ============================================================================
// 4. Process Lifecycle, Multitasking & Architecture Setup
// ============================================================================

static int64_t sys_futex_handler(uint32_t *uaddr, int op, uint32_t val, 
                                 const struct linux_timespec *timeout, 
                                 uint32_t *uaddr2, uint32_t val3) {
    (void)uaddr2; (void)val3;
    if (!uaddr) return -EFAULT;

    // Strip Linux flags: FUTEX_PRIVATE_FLAG (128) and FUTEX_CLOCK_REALTIME (256)
    int cmd = op & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);

    // 1. FUTEX_WAIT / FUTEX_WAIT_BITSET
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
        // Atomic compare: if memory already changed, return immediately
        if (!user_u32_writable(uaddr)) return -EFAULT;
        if (*uaddr != val) {
            return -EAGAIN;
        }
        if (current_task->sigpending & ~current_task->sigmask) {
            return -EINTR;
        }

        current_task->futex_addr = (uint64_t)uaddr;

        if (timeout) {
            uint64_t wait_ticks = (timeout->tv_sec * 250) + (timeout->tv_nsec / 4000000ULL);
            if (wait_ticks == 0) wait_ticks = 1;

            sched_make_sleep(current_task, tick + wait_ticks);
            sched_yield();

            // If still pointing to futex address, sleep expired before wake
            if (current_task->futex_addr != 0) {
                current_task->futex_addr = 0;
                return -ETIMEDOUT;
            }
        } else {
            sched_block(current_task);
            sched_yield();
            if (current_task->sigpending & ~current_task->sigmask) {
                current_task->futex_addr = 0;
                return -EINTR;
            }
        }

        current_task->futex_addr = 0;
        return 0;
    }

    // 2. FUTEX_WAKE / FUTEX_WAKE_BITSET
    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        int woken = 0;
        extern task_t *task_list;
        if (task_list) {
            task_t *curr = task_list;
            do {
                if (curr->futex_addr == (uint64_t)uaddr) {
                    curr->futex_addr = 0;
                    if (curr->state == TASK_STATE_BLOCKED || curr->state == TASK_STATE_SLEEPING) {
                        sched_unblock(curr);
                    }
                    woken++;
                    if ((uint32_t)woken >= val) break;
                }
                curr = curr->next;
            } while (curr && curr != task_list);
        }
        return woken;
    }

    return -ENOSYS;
}

static bool process_has_other_live_tasks(process_t *proc) {
    extern task_t *task_list;
    if (!task_list) return false;
    task_t *curr = task_list;
    do {
        if (curr != current_task && curr->process == proc && curr->state != TASK_STATE_ZOMBIE) {
            return true;
        }
        curr = curr->next;
    } while (curr && curr != task_list);
    return false;
}

// Release every descriptor of a process (the last task of it is going away)
static void close_process_files(process_t *proc) {
    for (int fd = 0; fd < MAX_OPEN_FILES; fd++) {
        vfs_node_t *node = proc->files[fd];
        if (!node) continue;
        proc->files[fd] = NULL;
        proc->file_offsets[fd] = 0;
        proc->file_flags[fd] = 0;
        if (node->refcount > 1) {
            node->refcount--;
        } else {
            node->refcount = 0;
            vfs_close(node);
        }
    }
}

static void wake_parent_of(process_t *proc) {
    extern task_t *task_list;
    if (!task_list) return;
    task_t *curr = task_list;
    do {
        if (curr->process && curr->process->pid == proc->parent_pid &&
            curr->state == TASK_STATE_BLOCKED) {
            sched_unblock(curr);
        }
        curr = curr->next;
    } while (curr && curr != task_list);
}

// Terminate a task other than the current one (kill): it never runs again
static void process_terminate_task(task_t *task, int code) {
    process_t *proc = task->process;
    task->state = TASK_STATE_ZOMBIE;
    task->running = false;
    sched_forget(task);
    if (!proc) return;
    proc->exit_code = code;
    proc->exited = true;
    if (!process_has_other_live_tasks(proc)) {
        close_process_files(proc);
        wake_parent_of(proc);
    }
}

// Fatal fault in user mode: same cleanup as exit(), never returns
void process_exit_current(int code) {
    sys_exit_handler(code);
}

static int64_t sys_exit_handler(int code) {
    if (current_task) {
        // POSIX Thread Termination Notification (CLONE_CHILD_CLEARTID).
        // The pointer lives in user memory and may be stale (unmapped after
        // munmap/brk shrink, or never set): probe before touching it, or the
        // Ring-0 write below turns into a fatal kernel #PF (memtest crash).
        if (current_task->clear_child_tid) {
            uint32_t *tid_ptr = (uint32_t *)current_task->clear_child_tid;
            if (user_u32_writable(tid_ptr)) {
                *tid_ptr = 0;
                // Wake all threads blocked in pthread_join on this TID
                sys_futex_handler(tid_ptr, FUTEX_WAKE, 1, NULL, NULL, 0);
            } else {
                char diag[96];
                snprintf(diag, sizeof(diag),
                         "[EXIT] stale clear_child_tid 0x%llx ignored (pid %llu)\n",
                         (unsigned long long)current_task->clear_child_tid,
                         (unsigned long long)(current_task->process
                             ? current_task->process->pid : 0));
                serial_puts(COM1, diag);
            }
            current_task->clear_child_tid = 0;
        }

        if (current_task->process) {
            current_task->process->exit_code = code;
            current_task->process->exited = true;

            // Last task of the process: release its descriptors so pipe readers see EOF
            if (!process_has_other_live_tasks(current_task->process)) {
                for (int fd = 0; fd < MAX_OPEN_FILES; fd++) {
                    if (current_task->process->files[fd]) {
                        sys_close_handler(fd);
                    }
                }
            }

            // Wake up parent process if waiting in wait4
            extern task_t *task_list;
            if (task_list) {
                task_t *curr = task_list;
                do {
                    if (curr->process && curr->process->pid == current_task->process->parent_pid) {
                        if (curr->state == TASK_STATE_BLOCKED) {
                            sched_unblock(curr);
                        }
                    }
                    curr = curr->next;
                } while (curr && curr != task_list);
            }
        }

        current_task->state = TASK_STATE_ZOMBIE;
        current_task->running = false;
    }

    sched_yield();
    for (;;) { __asm__ volatile("hlt"); }
    return 0;
}

struct msghdr {
    void *msg_name;
    uint32_t msg_namelen;
    struct iovec *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    int msg_flags;
};

// fd -> AF_INET socket id, or -1 for anything else
static int fd_inet_sock(int fd) {
    if (!current_task || !current_task->process) return -1;
    if (fd < 0 || fd >= MAX_OPEN_FILES) return -1;
    vfs_node_t *node = current_task->process->files[fd];
    if (!node || node->ops != &inet_socket_vfs_ops || !node->ptr) return -1;
    return inet_sock_id(node);
}

static bool fd_nonblock(int fd) {
    return (current_task->process->file_flags[fd] & O_NONBLOCK) != 0;
}

// Copy an IPv4 address out to a user sockaddr, honouring the buffer size given
static void put_sockaddr_in(void *addr, uint32_t *addrlen, uint32_t ip, uint16_t port) {
    if (!addr || !addrlen) return;
    struct linux_sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_port = HTONS(port);
    in.sin_addr = HTONL(ip);
    uint32_t n = *addrlen < sizeof(in) ? *addrlen : (uint32_t)sizeof(in);
    memcpy(addr, &in, n);
    *addrlen = sizeof(in);
}

static int get_sockaddr_in(const void *addr, uint32_t addrlen, uint32_t *ip, uint16_t *port) {
    if (!addr || addrlen < sizeof(uint16_t)) return -EINVAL;
    const struct linux_sockaddr_in *in = (const struct linux_sockaddr_in *)addr;
    if (in->sin_family == 0) { // AF_UNSPEC: dissolve a UDP association
        *ip = 0;
        *port = 0;
        return 0;
    }
    if (in->sin_family != AF_INET) return -EAFNOSUPPORT;
    if (addrlen < 8) return -EINVAL;
    *ip = HTONL(in->sin_addr);
    *port = HTONS(in->sin_port);
    return 0;
}

static int64_t sys_sendto_handler(int fd, const void *buf, size_t len, int flags,
                                  const void *dest, uint32_t destlen) {
    int sid = fd_inet_sock(fd);
    if (sid < 0) return sys_write_handler(fd, buf, len);
    if (len && !validate_user_memory(buf, len, false)) return -EFAULT;

    uint32_t ip;
    uint16_t port;
    bool nonblock = fd_nonblock(fd) || (flags & SOCK_MSG_DONTWAIT);
    if (dest && destlen && sock_type(sid) == SOCK_TYPE_DGRAM) {
        int err = get_sockaddr_in(dest, destlen, &ip, &port);
        if (err) return err;
        return sock_sendto(sid, buf, (uint32_t)len, &ip, &port, nonblock);
    }
    return sock_sendto(sid, buf, (uint32_t)len, NULL, NULL, nonblock);
}

static int64_t sys_recvfrom_handler(int fd, void *buf, size_t len, int flags,
                                    void *src, uint32_t *srclen) {
    int sid = fd_inet_sock(fd);
    if (sid < 0) return sys_read_handler(fd, buf, len);
    if (len && !validate_user_memory(buf, len, true)) return -EFAULT;

    uint32_t ip = 0;
    uint16_t port = 0;
    int64_t n = sock_recvfrom(sid, buf, (uint32_t)len, &ip, &port, flags, fd_nonblock(fd));
    if (n >= 0 && src && srclen) put_sockaddr_in(src, srclen, ip, port);
    return n;
}

static int64_t sys_sendmsg_handler(int fd, const struct msghdr *msg, int flags) {
    if (!msg || (!msg->msg_iov && msg->msg_iovlen)) return -EINVAL;
    int sid = fd_inet_sock(fd);
    if (sid < 0) {
        if (msg->msg_iovlen == 0) return 0;
        return sys_writev_handler(fd, msg->msg_iov, (int)msg->msg_iovlen);
    }

    // Gather the iovecs: a datagram must leave in one piece
    size_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) total += msg->msg_iov[i].iov_len;
    if (total > 65536) return -EMSGSIZE;
    uint8_t *kbuf = (uint8_t *)kmalloc(total ? total : 1);
    if (!kbuf) return -ENOMEM;
    size_t off = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) {
        memcpy(kbuf + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
        off += msg->msg_iov[i].iov_len;
    }
    int64_t ret = sys_sendto_handler(fd, kbuf, total, flags, msg->msg_name, msg->msg_namelen);
    kfree(kbuf);
    return ret;
}

static int64_t sys_recvmsg_handler(int fd, struct msghdr *msg, int flags) {
    if (!msg || (!msg->msg_iov && msg->msg_iovlen)) return -EINVAL;
    int sid = fd_inet_sock(fd);
    if (sid < 0) {
        if (msg->msg_iovlen == 0) return 0;
        return sys_readv_handler(fd, msg->msg_iov, (int)msg->msg_iovlen);
    }

    size_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) total += msg->msg_iov[i].iov_len;
    if (total > 262144) total = 262144;
    uint8_t *kbuf = (uint8_t *)kmalloc(total ? total : 1);
    if (!kbuf) return -ENOMEM;

    uint32_t ip = 0;
    uint16_t port = 0;
    int64_t n = sock_recvfrom(sid, kbuf, (uint32_t)total, &ip, &port, flags, fd_nonblock(fd));
    if (n > 0) {
        size_t off = 0;
        for (size_t i = 0; i < msg->msg_iovlen && off < (size_t)n; i++) {
            size_t chunk = msg->msg_iov[i].iov_len;
            if (chunk > (size_t)n - off) chunk = (size_t)n - off;
            memcpy(msg->msg_iov[i].iov_base, kbuf + off, chunk);
            off += chunk;
        }
    }
    kfree(kbuf);
    if (n >= 0) {
        if (msg->msg_name) put_sockaddr_in(msg->msg_name, &msg->msg_namelen, ip, port);
        msg->msg_controllen = 0;
        msg->msg_flags = 0;
    }
    return n;
}

static int64_t sys_setsockopt_handler(int fd, int level, int optname, const void *optval, uint32_t optlen) {
    int sid = fd_inet_sock(fd);
    if (sid < 0) return 0; // AF_UNIX: options are accepted and ignored
    return sock_setsockopt(sid, level, optname, optval, optlen);
}

static int64_t sys_getsockopt_handler(int fd, int level, int optname, void *optval, uint32_t *optlen) {
    int sid = fd_inet_sock(fd);
    if (sid >= 0) return sock_getsockopt(sid, level, optname, optval, optlen);
    if (level == 1 /* SOL_SOCKET */ && optname == 17 /* SO_PEERCRED */) {
        // struct ucred { pid, uid, gid }: everything runs as root here
        if (!optval || !optlen || *optlen < 12) return -EINVAL;
        int32_t *cred = (int32_t *)optval;
        cred[0] = current_task && current_task->process ? (int32_t)current_task->process->pid : 1;
        cred[1] = 0;
        cred[2] = 0;
        *optlen = 12;
        return 0;
    }
    if (optval && optlen && *optlen >= sizeof(int)) {
        *(int *)optval = 0; // SO_ERROR = 0 (No error)
        *optlen = sizeof(int);
    }
    return 0;
}

static int64_t sys_getpeername_handler(int fd, struct sockaddr_un *addr, uint32_t *addrlen) {
    int sid = fd_inet_sock(fd);
    if (sid >= 0) {
        uint32_t ip;
        uint16_t port;
        int err = sock_getname(sid, true, &ip, &port);
        if (err) return err;
        put_sockaddr_in(addr, addrlen, ip, port);
        return 0;
    }
    if (addr && addrlen && *addrlen >= sizeof(struct sockaddr_un)) {
        addr->sun_family = AF_UNIX;
        strcpy(addr->sun_path, "/tmp/.X11-unix/X0");
        *addrlen = sizeof(struct sockaddr_un);
    }
    return 0;
}

static int64_t sys_getsockname_handler(int fd, struct sockaddr_un *addr, uint32_t *addrlen) {
    int sid = fd_inet_sock(fd);
    if (sid >= 0) {
        uint32_t ip;
        uint16_t port;
        int err = sock_getname(sid, false, &ip, &port);
        if (err) return err;
        put_sockaddr_in(addr, addrlen, ip, port);
        return 0;
    }
    return sys_getpeername_handler(fd, addr, addrlen);
}

static int64_t sys_shutdown_handler(int fd, int how) {
    int sid = fd_inet_sock(fd);
    if (sid >= 0) return sock_shutdown(sid, how);
    return 0;
}

static int64_t sys_clone_handler(uint64_t flags, uint64_t stack_top, int *parent_tid, int *child_tid, uint64_t tls, syscall_regs_t *regs) {
    if (!current_task || !current_task->process) return -EAGAIN;

    reap_orphan_zombies();
    if (pmm_get_free_pages() < PMM_RESERVE_PAGES) {
        return -EAGAIN;
    }

    // Validate user TID pointers BEFORE allocating anything: these are
    // written directly in Ring 0 below, and a stale pointer would #PF
    // the kernel instead of failing the syscall with -EFAULT.
    if ((flags & CLONE_PARENT_SETTID) && parent_tid &&
        !user_u32_writable((const uint32_t *)parent_tid)) {
        return -EFAULT;
    }
    if ((flags & CLONE_CHILD_SETTID) && child_tid &&
        !user_u32_writable((const uint32_t *)child_tid)) {
        return -EFAULT;
    }

    // 1. Force save the current live FPU/SSE registers into current_task before cloning!
    fpu_save(task_fpu_area(current_task));

    page_table_t *child_pml4 = NULL;
    if (flags & CLONE_VM) {
        child_pml4 = (page_table_t *)VIRT(current_task->process->cr3);
    } else {
        child_pml4 = vmm_clone_address_space(current_task->process->cr3);
        if (!child_pml4) {
            return -ENOMEM;
        }
    }

    process_t *child_proc = current_task->process;
    if (!(flags & CLONE_THREAD)) {
        child_proc = (process_t *)kmalloc(sizeof(process_t));
        if (!child_proc) {
            if (!(flags & CLONE_VM)) vmm_destroy_address_space(PHYS(child_pml4));
            return -ENOMEM;
        }
        memset(child_proc, 0, sizeof(process_t));
        child_proc->pid = next_pid++;
        child_proc->parent_pid = current_task->process->pid;
        child_proc->pgid = current_task->process->pgid;
        child_proc->cr3 = (flags & CLONE_VM) ? current_task->process->cr3 : PHYS(child_pml4);
        child_proc->vm_shared = (flags & CLONE_VM) != 0;
        child_proc->brk = current_task->process->brk;
        child_proc->umask = current_task->process->umask;
        memcpy(child_proc->cwd, current_task->process->cwd, sizeof(child_proc->cwd));
        memcpy(child_proc->exe_path, current_task->process->exe_path, sizeof(child_proc->exe_path));
        memcpy(child_proc->cmdline, current_task->process->cmdline, sizeof(child_proc->cmdline));
        child_proc->cmdline_len = current_task->process->cmdline_len;
        child_proc->controlling_tty = current_task->process->controlling_tty;

        for (int i = 0; i < MAX_OPEN_FILES; i++) {
            child_proc->files[i] = current_task->process->files[i];
            if (child_proc->files[i]) {
                child_proc->files[i]->refcount++;
            }
            child_proc->file_offsets[i] = current_task->process->file_offsets[i];
            child_proc->file_flags[i] = current_task->process->file_flags[i];
        }
    }

    task_t *child_task = (task_t *)kmalloc(sizeof(task_t));
    if (!child_task) {
        if (!(flags & CLONE_THREAD)) kfree(child_proc);
        if (!(flags & CLONE_VM)) vmm_destroy_address_space(PHYS(child_pml4));
        return -ENOMEM;
    }
    memset(child_task, 0, sizeof(task_t));

    // Initialize FPU safely and copy verified parent state
    task_init_fpu(child_task);
    memcpy(task_fpu_area(child_task), task_fpu_area(current_task), 512);

    // Sanitize MXCSR to prevent #GP on fxrstor64
    uint32_t *mxcsr = (uint32_t *)((uint8_t *)task_fpu_area(child_task) + 24);
    *mxcsr &= 0xFFBF; // Mask out any illegal reserved bits

    child_task->id = (flags & CLONE_THREAD) ? next_pid++ : child_proc->pid;
    child_task->state = TASK_STATE_RUNNABLE;
    child_task->running = true;
    child_task->priority = current_task->priority;
    child_task->time_slice = 10;
    child_task->fs_base = (flags & CLONE_SETTLS) ? tls : current_task->fs_base;
    child_task->process = child_proc;
    child_task->sigpending = 0;
    child_task->sigmask = current_task->sigmask;
    child_task->has_saved_sigmask = false;

    child_task->kstack_at_bottom = (uint64_t)kmalloc(16384) + 16384;
    if (!child_task->kstack_at_bottom) {
        kfree(child_task);
        if (!(flags & CLONE_THREAD)) kfree(child_proc);
        if (!(flags & CLONE_VM)) vmm_destroy_address_space(PHYS(child_pml4));
        return -ENOMEM;
    }

    // Exact System V AMD64 context switch frame matching RESTORE_REGS order
    uint64_t *stack = (uint64_t *)child_task->kstack_at_bottom;

    *--stack = 0x1B;                                // SS (User Data)
    *--stack = stack_top ? stack_top : regs->rsp;   // RSP
    *--stack = 0x202;                               // RFLAGS (IF=1)
    *--stack = 0x23;                                // CS (User Code)
    *--stack = (regs->rcx != 0) ? regs->rcx : regs->rip; // RIP

    *--stack = 0;                                   // error_code
    *--stack = 0;                                   // int_no

    // GPRs: High address to low address (so pop r15 is popped first!)
    *--stack = 0;                                   // RAX = 0 in child process (POSIX fork)
    *--stack = regs->rbx;
    *--stack = regs->rcx;
    *--stack = regs->rdx;
    *--stack = regs->rbp;
    *--stack = regs->rsi;
    *--stack = regs->rdi;
    *--stack = regs->r8;
    *--stack = regs->r9;
    *--stack = regs->r10;
    *--stack = regs->r11;
    *--stack = regs->r12;
    *--stack = regs->r13;
    *--stack = regs->r14;
    *--stack = regs->r15;

    child_task->rsp = (uint64_t)stack;

    if ((flags & CLONE_PARENT_SETTID) && parent_tid) *parent_tid = (int)child_task->id;
    if ((flags & CLONE_CHILD_SETTID) && child_tid) *child_tid = (int)child_task->id;
    if (flags & CLONE_CHILD_CLEARTID) {
        child_task->clear_child_tid = (uint64_t)child_tid;
    }

    extern task_t *task_list;
    if (task_list) {
        child_task->next = task_list->next;
        child_task->prev = task_list;
        task_list->next->prev = child_task;
        task_list->next = child_task;
    } else {
        child_task->next = child_task;
        child_task->prev = child_task;
        task_list = child_task;
    }

    sched_enqueue(child_task);
    return (int64_t)child_task->id;
}

static int64_t sys_readlink_handler(const char *path, char *buf, size_t bufsiz) {
    if (!path || !buf || bufsiz == 0) return -EINVAL;

    if (strcmp(path, "/proc/self/exe") == 0) {
        const char *default_exe = "/bin/icewm";
        size_t len = strlen(default_exe);
        if (len > bufsiz) len = bufsiz;
        memcpy(buf, default_exe, len);
        return (int64_t)len;
    }

    return procfs_readlink(path, buf, bufsiz);
}

// Unlink a task from the task list and free it with its kernel stack
static void free_task_struct(task_t *task) {
    extern task_t *task_list;

    sched_forget(task);
    if (task->next == task) {
        task_list = NULL;
    } else {
        task->prev->next = task->next;
        task->next->prev = task->prev;
        if (task_list == task) task_list = task->next;
    }
    if (task->kstack_at_bottom) {
        kfree((void *)(task->kstack_at_bottom - 16384));
        task->kstack_at_bottom = 0;
    }
    kfree(task);
}

// Unlink a dead task and free its process, address space and kernel stack.
// Other threads of the same process go with it: they cannot outlive it.
static void release_task(task_t *child) {
    extern task_t *task_list;
    extern uint64_t kernel_cr3;

    if (child->process) {
        bool again = true;
        while (again && task_list) {
            again = false;
            task_t *t = task_list;
            do {
                if (t != child && t != current_task && t->process == child->process) {
                    free_task_struct(t);
                    again = true;
                    break;
                }
                t = t->next;
            } while (t && t != task_list);
        }
    }

    sched_forget(child);
    if (child->next == child) {
        task_list = NULL;
    } else {
        child->prev->next = child->next;
        child->next->prev = child->prev;
        if (task_list == child) task_list = child->next;
    }

    if (child->process) {
        if (child->process->cr3 != 0 && child->process->cr3 != kernel_cr3 && !child->process->vm_shared) {
            vmm_destroy_address_space(child->process->cr3);
        }
        kfree(child->process);
        child->process = NULL;
    }

    if (child->kstack_at_bottom) {
        kfree((void *)(child->kstack_at_bottom - 16384));
        child->kstack_at_bottom = 0;
    }

    kfree(child);
}

static bool process_alive(uint64_t pid) {
    extern task_t *task_list;
    if (!task_list || pid == 0) return false;
    task_t *curr = task_list;
    do {
        if (curr->process && curr->process->pid == pid && curr->state != TASK_STATE_ZOMBIE) {
            return true;
        }
        curr = curr->next;
    } while (curr && curr != task_list);
    return false;
}

// Zombies whose parent is gone can never be waited for: release them (the job
// init does on Linux). Thread groups are left alone.
static void reap_orphan_zombies(void) {
    extern task_t *task_list;
    bool again = true;
    while (again && task_list) {
        again = false;
        task_t *curr = task_list;
        do {
            task_t *next = curr->next;
            // parent_pid 0: started by the kernel itself (initproc watches those)
            if (curr != current_task && curr->state == TASK_STATE_ZOMBIE && curr->process &&
                curr->process->parent_pid != 0 && !process_alive(curr->process->parent_pid)) {
                bool shared = false;
                task_t *other = task_list;
                do {
                    if (other != curr && other->process == curr->process) shared = true;
                    other = other->next;
                } while (other && other != task_list && !shared);
                if (!shared) {
                    release_task(curr);
                    again = true;
                    break;
                }
            }
            curr = next;
        } while (curr && curr != task_list);
    }
}

static int64_t sys_wait4_handler(int pid, int *wstatus, int options) {
    if (!current_task || !current_task->process) return -ECHILD;

    extern task_t *task_list;

    for (;;) {
        bool have_child = false;
        task_t *child = NULL;

        if (task_list) {
            task_t *curr = task_list;
            do {
                if (curr->process && curr->process->parent_pid == current_task->process->pid) {
                    if (pid <= 0 || (int)curr->process->pid == pid) {
                        have_child = true;
                        if (curr->state == TASK_STATE_ZOMBIE || curr->process->exited) {
                            child = curr;
                            break;
                        }
                    }
                }
                curr = curr->next;
            } while (curr && curr != task_list);
        }

        if (child) {
            int child_pid = (int)child->process->pid;
            if (wstatus) {
                *wstatus = (child->process->exit_code & 0xFF) << 8;
            }
            release_task(child);
            return child_pid;
        }

        if (!have_child) {
            return -ECHILD;
        }

        if (options & 1) {
            return 0;
        }

        current_task->state = TASK_STATE_BLOCKED;
        current_task->running = false;
        sched_dequeue(current_task);
        sched_yield();
    }
}


static int64_t sys_arch_prctl_handler(int code, uint64_t addr) {
    if (!current_task) return -EINVAL;

    if (code == ARCH_SET_FS) {
        current_task->fs_base = addr;
        write_msr(0xC0000100, addr);
        return 0;
    } else if (code == ARCH_GET_FS) {
        if (!addr) return -EFAULT;
        *(uint64_t *)addr = current_task->fs_base;
        return 0;
    } else if (code == ARCH_SET_GS) {
        current_task->gs_base = addr;
        write_msr(0xC0000101, addr);
        return 0;
    } else if (code == ARCH_GET_GS) {
        if (!addr) return -EFAULT;
        *(uint64_t *)addr = current_task->gs_base;
        return 0;
    }
    return -EINVAL;
}

// ============================================================================
// 5. Signals & Synchronization (Futex, Signal Actions, RT Mask)
// ============================================================================

static int64_t sys_rt_sigaction_handler(int signum, const struct linux_sigaction *act, struct linux_sigaction *oldact, size_t sigsetsize) {
    (void)sigsetsize;
    if (signum <= 0 || signum >= NSIG || signum == SIGKILL || signum == SIGSTOP) return -EINVAL;
    if (!current_task || !current_task->process) return -EINVAL;

    sigaction_info_t *entry = &current_task->process->sigactions[signum];
    if (oldact) {
        oldact->sa_handler = (void (*)(int))entry->handler;
        oldact->sa_flags = entry->flags;
        oldact->sa_restorer = (void (*)(void))entry->restorer;
        oldact->sa_mask = entry->mask;
    }
    if (act) {
        entry->handler = (uint64_t)act->sa_handler;
        entry->flags = act->sa_flags;
        entry->restorer = (uint64_t)act->sa_restorer;
        entry->mask = act->sa_mask;
    }
    return 0;
}

static int64_t sys_rt_sigprocmask_handler(int how, const uint64_t *set, uint64_t *oldset, size_t sigsetsize) {
    (void)sigsetsize;
    if (!current_task || !current_task->process) return -EINVAL;

    if (oldset) {
        *oldset = current_task->sigmask;
    }
    if (set) {
        if (how == SIG_BLOCK) current_task->sigmask |= *set;
        else if (how == SIG_UNBLOCK) current_task->sigmask &= ~(*set);
        else if (how == SIG_SETMASK) current_task->sigmask = *set;
        else return -EINVAL;
    }
    return 0;
}

typedef struct {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    int32_t _pad0;
    uint64_t si_addr;
    uint8_t _pad[128 - 24];
} __attribute__((packed)) linux_siginfo_t;

typedef struct {
    uint64_t uc_flags;
    uint64_t uc_link;
    uint64_t ss_sp;
    int32_t  ss_flags;
    int32_t  _ss_pad;
    uint64_t ss_size;
    uint64_t gregs[23];
    uint64_t fpregs;
    uint64_t _mc_res[8];
    uint64_t uc_sigmask;
    uint8_t  _rest[936 - 304];
} __attribute__((packed)) linux_ucontext_t;

typedef struct {
    uint64_t pretcode;
    linux_ucontext_t uc;
    linux_siginfo_t info;
    uint64_t _fp_pad;
    uint8_t fpstate[512];
} __attribute__((packed)) linux_rt_sigframe_t;

_Static_assert(sizeof(linux_siginfo_t) == 128, "linux_siginfo_t size mismatch");
_Static_assert(sizeof(linux_ucontext_t) == 936, "linux_ucontext_t size mismatch");

bool signal_deliver_trap(void *cpu_state_ptr, int signum, uint64_t fault_addr) {
    cpu_state_t *state = (cpu_state_t *)cpu_state_ptr;
    if (!state || !current_task || !current_task->process) return false;
    if (signum <= 0 || signum >= NSIG) return false;

    sigaction_info_t *entry = &current_task->process->sigactions[signum];
    if (entry->handler <= 1) return false;

    uint64_t sp = state->user_rsp;
    if (sp < 0x10000ULL + 128ULL + sizeof(linux_rt_sigframe_t)) return false;
    sp -= 128; // x86_64 red zone
    sp -= sizeof(linux_rt_sigframe_t);
    sp &= ~15ULL;
    sp -= 8; // pretcode at sp (sp % 16 == 8), &uc at sp + 8 (16-byte aligned)

    if (!validate_user_memory((void *)sp, sizeof(linux_rt_sigframe_t), true)) {
        return false;
    }

    linux_rt_sigframe_t *frame = (linux_rt_sigframe_t *)sp;
    memset(frame, 0, sizeof(*frame));
    frame->pretcode = entry->restorer;
    __asm__ volatile("fxsave64 (%0)" :: "r"(frame->fpstate) : "memory");
    frame->uc.fpregs = (uint64_t)frame->fpstate;

    frame->info.si_signo = signum;
    frame->info.si_code = 1; // SEGV_MAPERR / generic trap
    frame->info.si_addr = fault_addr;

    frame->uc.gregs[0]  = state->r8;
    frame->uc.gregs[1]  = state->r9;
    frame->uc.gregs[2]  = state->r10;
    frame->uc.gregs[3]  = state->r11;
    frame->uc.gregs[4]  = state->r12;
    frame->uc.gregs[5]  = state->r13;
    frame->uc.gregs[6]  = state->r14;
    frame->uc.gregs[7]  = state->r15;
    frame->uc.gregs[8]  = state->rdi;
    frame->uc.gregs[9]  = state->rsi;
    frame->uc.gregs[10] = state->rbp;
    frame->uc.gregs[11] = state->rbx;
    frame->uc.gregs[12] = state->rdx;
    frame->uc.gregs[13] = state->rax;
    frame->uc.gregs[14] = state->rcx;
    frame->uc.gregs[15] = state->user_rsp;
    frame->uc.gregs[16] = state->rip;
    frame->uc.gregs[17] = state->rflags;
    frame->uc.gregs[18] = (state->cs & 0xFFFF) | ((state->ss & 0xFFFF) << 48);
    frame->uc.gregs[19] = state->error_code;
    frame->uc.gregs[20] = state->int_no;
    uint64_t restore_mask = current_task->has_saved_sigmask ? current_task->saved_sigmask : current_task->sigmask;
    current_task->has_saved_sigmask = false;
    frame->uc.gregs[21] = restore_mask;
    frame->uc.gregs[22] = fault_addr;
    frame->uc.uc_sigmask = restore_mask;

    if (!(entry->flags & 0x40000000ULL /* SA_NODEFER */)) {
        current_task->sigmask |= entry->mask | (1ULL << (signum - 1));
    } else {
        current_task->sigmask |= entry->mask;
    }

    state->rdi = (uint64_t)signum;
    state->rsi = (uint64_t)&frame->info;
    state->rdx = (uint64_t)&frame->uc;
    state->rax = 0;
    state->rip = entry->handler;
    state->user_rsp = sp;
    state->cs = 0x23;
    state->ss = 0x1B;
    state->rflags &= ~(1ULL << 10); // Clear DF for System V ABI
    return true;
}

void signal_deliver_pending_cpu(void *cpu_state_ptr) {
    cpu_state_t *state = (cpu_state_t *)cpu_state_ptr;
    if (!state || state->cs != 0x23) return;
    if (!current_task || !current_task->process || current_task->sigpending == 0) return;

    uint64_t deliverable = current_task->sigpending & ~current_task->sigmask;
    if (deliverable == 0) return;

    for (int sig = 1; sig < NSIG; sig++) {
        uint64_t bit = 1ULL << (sig - 1);
        if ((deliverable & bit) && current_task->process->sigactions[sig].handler > 1) {
            current_task->sigpending &= ~bit;
            signal_deliver_trap(state, sig, 0);
            break;
        }
    }
}

static void signal_deliver_pending_syscall(syscall_regs_t *regs) {
    if (!regs || !current_task || !current_task->process || current_task->sigpending == 0) return;
    cpu_state_t tmp;
    tmp.r15 = regs->r15; tmp.r14 = regs->r14; tmp.r13 = regs->r13; tmp.r12 = regs->r12;
    tmp.r11 = regs->r11; tmp.r10 = regs->r10; tmp.r9  = regs->r9;  tmp.r8  = regs->r8;
    tmp.rdi = regs->rdi; tmp.rsi = regs->rsi; tmp.rbp = regs->rbp;
    tmp.rdx = regs->rdx; tmp.rcx = regs->rcx; tmp.rbx = regs->rbx; tmp.rax = regs->rax;
    tmp.int_no = 0; tmp.error_code = 0;
    tmp.rip = regs->rip; tmp.cs = regs->cs; tmp.rflags = regs->rflags;
    tmp.user_rsp = regs->rsp; tmp.ss = regs->ss;

    signal_deliver_pending_cpu(&tmp);
    if (tmp.rip != regs->rip) {
        regs->r15 = tmp.r15; regs->r14 = tmp.r14; regs->r13 = tmp.r13; regs->r12 = tmp.r12;
        regs->r11 = tmp.r11; regs->r10 = tmp.r10; regs->r9  = tmp.r9;  regs->r8  = tmp.r8;
        regs->rdi = tmp.rdi; regs->rsi = tmp.rsi; regs->rbp = tmp.rbp;
        regs->rdx = tmp.rdx; regs->rcx = tmp.rcx; regs->rbx = tmp.rbx; regs->rax = tmp.rax;
        regs->rip = tmp.rip; regs->cs = tmp.cs; regs->rflags = tmp.rflags;
        regs->rsp = tmp.user_rsp; regs->ss = tmp.ss;
    }
}

static int64_t sys_tkill_handler(int tgid, int tid, int sig) {
    if (sig < 0 || sig >= NSIG) return -EINVAL;
    extern task_t *task_list;
    if (!task_list) return -ESRCH;

    task_t *curr = task_list;
    task_t *target = NULL;
    do {
        if ((int)curr->id == tid && curr->state != TASK_STATE_ZOMBIE) {
            if (tgid <= 0 || (curr->process && (int)curr->process->pid == tgid)) {
                target = curr;
                break;
            }
        }
        curr = curr->next;
    } while (curr && curr != task_list);

    if (!target) return -ESRCH;
    if (sig == 0) return 0;

    if (sig == SIGKILL || sig == SIGTERM) {
        if (target == current_task) sys_exit_handler(128 + sig);
        else process_terminate_task(target, 128 + sig);
        return 0;
    }

    if (target->process && target->process->sigactions[sig].handler > 1) {
        target->sigpending |= (1ULL << (sig - 1));
        if (target->state == TASK_STATE_BLOCKED || target->state == TASK_STATE_SLEEPING) {
            sched_unblock(target);
        }
    }
    return 0;
}

static int64_t sys_rt_sigreturn_handler(syscall_regs_t *regs) {
    if (!regs || !current_task || !current_task->process) return -EINVAL;
    const linux_ucontext_t *uc = (const linux_ucontext_t *)regs->rsp;
    if (!validate_user_memory(uc, sizeof(*uc), false)) {
        process_exit_current(139);
        return -EFAULT;
    }

    regs->r8  = uc->gregs[0];
    regs->r9  = uc->gregs[1];
    regs->r10 = uc->gregs[2];
    regs->r11 = uc->gregs[3];
    regs->r12 = uc->gregs[4];
    regs->r13 = uc->gregs[5];
    regs->r14 = uc->gregs[6];
    regs->r15 = uc->gregs[7];
    regs->rdi = uc->gregs[8];
    regs->rsi = uc->gregs[9];
    regs->rbp = uc->gregs[10];
    regs->rbx = uc->gregs[11];
    regs->rdx = uc->gregs[12];
    regs->rax = uc->gregs[13];
    regs->rcx = uc->gregs[14];
    regs->rsp = uc->gregs[15];
    regs->rip = uc->gregs[16];
    regs->rflags = (uc->gregs[17] & 0x254DD5ULL) | 0x202ULL;
    regs->cs = 0x23;
    regs->ss = 0x1B;
    current_task->sigmask = uc->uc_sigmask;

    if (uc->fpregs != 0 && validate_user_memory((const void *)uc->fpregs, 512, false)) {
        uint8_t kfp_buf[512 + 16];
        uint8_t *kfp = (uint8_t *)(((uintptr_t)kfp_buf + 15) & ~15ULL);
        memcpy(kfp, (const void *)uc->fpregs, 512);
        uint32_t *mxcsr = (uint32_t *)(kfp + 24);
        *mxcsr &= 0xFFBFU;
        __asm__ volatile("fxrstor64 (%0)" :: "r"(kfp) : "memory");
    }
    return (int64_t)regs->rax;
}

// ============================================================================
// 6. Time, Polling, and System Statistics
// ============================================================================

static int64_t sys_clock_gettime_handler(int clock_id, struct linux_timespec *tp) {
    if (!tp) return -EFAULT;
    // CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_COARSE, CLOCK_BOOTTIME count from boot
    if (clock_id == 1 || clock_id == 4 || clock_id == 6 || clock_id == 7) {
        uint64_t now = tick;
        tp->tv_sec = now / TIMER_HZ;
        tp->tv_nsec = (now % TIMER_HZ) * (1000000000ULL / TIMER_HZ);
        return 0;
    }
    tp->tv_sec = rtc_get_unix_timestamp();
    tp->tv_nsec = (tick % 100) * 10000000ULL;
    return 0;
}

static int64_t sys_gettimeofday_handler(struct linux_timeval *tv, struct linux_timezone *tz) {
    if (tv) {
        tv->tv_sec = rtc_get_unix_timestamp();
        tv->tv_usec = (tick % 100) * 10000ULL;
    }
    if (tz) {
        tz->tz_minuteswest = 0;
        tz->tz_dsttime = 0;
    }
    return 0;
}

static int64_t sys_nanosleep_handler(const struct linux_timespec *req, struct linux_timespec *rem) {
    (void)rem;
    if (!req) return -EFAULT;
    uint64_t target_tick = tick + (req->tv_sec * 100 + req->tv_nsec / 10000000ULL);
    if (target_tick > tick) {
        sched_make_sleep(current_task, target_tick);
        sched_yield();
    }
    return 0;
}

static int poll_scan_fds(struct linux_pollfd *fds, uint64_t nfds) {
    int ready = 0;

    for (uint64_t i = 0; i < nfds; i++) {
        fds[i].revents = 0;
        int fd = fds[i].fd;
        if (fd < 0 || fd >= MAX_OPEN_FILES) continue;

        // 1. TTY / Console Standard Input (fd 0)
        if (fd == 0) {
            if ((fds[i].events & (POLLIN | POLLRDNORM)) && tty_has_input()) {
                fds[i].revents |= (fds[i].events & (POLLIN | POLLRDNORM));
                ready++;
            }
        } 
        // 2. TTY / Console Standard Output (fd 1, 2)
        else if (fd == 1 || fd == 2) {
            if (fds[i].events & (POLLOUT | POLLWRNORM)) {
                fds[i].revents |= (fds[i].events & (POLLOUT | POLLWRNORM));
                ready++;
            }
        }

        // 3. File descriptors & Sockets
        if (current_task && current_task->process) {
            vfs_node_t *node = current_task->process->files[fd];
            if (!node) continue;
            bool pipe_readable, pipe_writable, pipe_hangup, pipe_error;

            // Console opened by name (the X server reads keys from /dev/tty0)
            if (fd > 2 && strncmp(node->name, "tty", 3) == 0) {
                if ((fds[i].events & (POLLIN | POLLRDNORM)) && tty_has_input()) {
                    fds[i].revents |= (fds[i].events & (POLLIN | POLLRDNORM));
                }
                fds[i].revents |= (fds[i].events & (POLLOUT | POLLWRNORM));
                if (fds[i].revents) ready++;
            }
            // eventfd counters
            else if (node->ops == &eventfd_vfs_ops) {
                if ((fds[i].events & (POLLIN | POLLRDNORM)) && eventfd_readable(node)) {
                    fds[i].revents |= (fds[i].events & (POLLIN | POLLRDNORM));
                }
                fds[i].revents |= (fds[i].events & (POLLOUT | POLLWRNORM));
                if (fds[i].revents) ready++;
            }
            // IPv4 sockets
            else if (node->ops == &inet_socket_vfs_ops && node->ptr) {
                int ev = sock_poll(inet_sock_id(node));
                short want = fds[i].events | POLLERR | POLLHUP;
                if (ev & SOCK_POLLIN) ev |= POLLRDNORM;
                if (ev & SOCK_POLLOUT) ev |= POLLWRNORM;
                fds[i].revents |= (short)(ev & want);
                if (fds[i].revents) ready++;
            }
            // UNIX Domain Sockets
            else if (node->ops == &unix_socket_vfs_ops && node->ptr) {
                unix_socket_t *s = (unix_socket_t *)node->ptr;

                if ((fds[i].events & (POLLIN | POLLRDNORM)) && unix_socket_can_read(s)) {
                    fds[i].revents |= (fds[i].events & (POLLIN | POLLRDNORM));
                    ready++;
                }
                if ((fds[i].events & (POLLOUT | POLLWRNORM)) && unix_socket_can_write(s)) {
                    fds[i].revents |= (fds[i].events & (POLLOUT | POLLWRNORM));
                    ready++;
                }
                if (s->peer_closed) {
                    fds[i].revents |= POLLHUP;
                    ready++;
                }
            }
            // Pipes (e.g. reading a posix_spawn child's stdout)
            else if (pipe_poll_state(node, &pipe_readable, &pipe_writable, &pipe_hangup, &pipe_error)) {
                bool counted = fds[i].revents != 0; // stdout/stderr may already be marked writable above
                if ((fds[i].events & (POLLIN | POLLRDNORM)) && pipe_readable) {
                    fds[i].revents |= (fds[i].events & (POLLIN | POLLRDNORM));
                }
                if ((fds[i].events & (POLLOUT | POLLWRNORM)) && pipe_writable) {
                    fds[i].revents |= (fds[i].events & (POLLOUT | POLLWRNORM));
                }
                if (pipe_hangup) fds[i].revents |= POLLHUP;
                if (pipe_error) fds[i].revents |= POLLERR;
                if (!counted && fds[i].revents) ready++;
            }
            // Pseudo-Terminal (PTY) master or slave
            else if (pty_is_master_node(node) || pty_is_slave_node(node)) {
                bool pty_readable = false, pty_writable = false, pty_hangup = false, pty_error = false;
                if (pty_poll_state(node, &pty_readable, &pty_writable, &pty_hangup, &pty_error)) {
                    bool counted = fds[i].revents != 0;
                    if ((fds[i].events & (POLLIN | POLLRDNORM)) && pty_readable) {
                        fds[i].revents |= (fds[i].events & (POLLIN | POLLRDNORM));
                    }
                    if ((fds[i].events & (POLLOUT | POLLWRNORM)) && pty_writable) {
                        fds[i].revents |= (fds[i].events & (POLLOUT | POLLWRNORM));
                    }
                    if (pty_hangup) fds[i].revents |= POLLHUP;
                    if (pty_error)  fds[i].revents |= POLLERR;
                    if (!counted && fds[i].revents) ready++;
                }
            }
            // Mouse device /dev/mouse or /dev/input/mice
            else if ((node->ops == &g_mousedev_fops || node->ops == &g_evdev_mouse_fops)) {
                if ((fds[i].events & (POLLIN | POLLRDNORM)) && evdev_mouse_has_data()) {
                    fds[i].revents |= (fds[i].events & (POLLIN | POLLRDNORM));
                    ready++;
                }
            }
        }
    }

    return ready;
}

static int64_t sys_poll_handler(struct linux_pollfd *fds, uint64_t nfds, int timeout) {
    if (!fds && nfds > 0) return -EFAULT;

    rtl8139_poll(); // fresh network state before reporting socket readiness

    // Fast path: Check immediately without sleeping
    int ready = poll_scan_fds(fds, nfds);
    if (ready > 0 || timeout == 0) {
        return ready;
    }

    uint64_t start_tick = tick;
    uint64_t max_ticks = (timeout < 0) ? (uint64_t)-1 : ((uint64_t)timeout * 250 / 1000);
    
    // Sleep path: sleep until next tick or timeout instead of busy-looping
    while (ready == 0) {
        if (timeout >= 0 && (tick - start_tick) >= max_ticks) {
            break;
        }

        // Producers wake us at once; the short deadline covers sources without hooks
        io_wait_prepare();
        sched_make_sleep(current_task, tick + 2);
        sched_yield();
        io_wait_done();

        rtl8139_poll();
        ready = poll_scan_fds(fds, nfds);
    }

    return ready;
}

static int64_t sys_pselect6_handler(int nfds, void *readfds, void *writefds, void *exceptfds, 
                                   const struct linux_timespec *timeout, const void *sigmask) {
    (void)exceptfds; (void)sigmask;
    if (nfds < 0) return -EINVAL;
    if (nfds > MAX_OPEN_FILES) nfds = MAX_OPEN_FILES;

    uint8_t *rfds = (uint8_t *)readfds;
    uint8_t *wfds = (uint8_t *)writefds;

    int bytes = (nfds + 7) / 8;
    uint8_t orig_rfds[MAX_OPEN_FILES / 8 + 1];
    uint8_t orig_wfds[MAX_OPEN_FILES / 8 + 1];
    memset(orig_rfds, 0, sizeof(orig_rfds));
    memset(orig_wfds, 0, sizeof(orig_wfds));

    if (rfds) memcpy(orig_rfds, rfds, bytes);
    if (wfds) memcpy(orig_wfds, wfds, bytes);

    uint64_t start_tick = tick;
    uint64_t max_ticks = (timeout == NULL) ? (uint64_t)-1 : (timeout->tv_sec * 250 + timeout->tv_nsec / 4000000ULL);

    for (;;) {
        int ready = 0;

        // Clear output bitmasks for current poll iteration
        if (rfds) memset(rfds, 0, bytes);
        if (wfds) memset(wfds, 0, bytes);

        for (int fd = 0; fd < nfds; fd++) {
            int byte = fd / 8;
            int bit = fd % 8;

            // 1. Check Read Readiness
            if (orig_rfds[byte] & (1 << bit)) {
                bool can_read = false;

                if (fd == 0 && tty_has_input()) {
                    can_read = true;
                } else if (current_task && current_task->process && fd < MAX_OPEN_FILES) {
                    vfs_node_t *node = current_task->process->files[fd];
                    if (node) {
                        // Pseudo-terminal (PTY) master or slave
                        if (pty_is_master_node(node) || pty_is_slave_node(node)) {
                            bool pr = false, pw = false, ph = false, pe = false;
                            if (pty_poll_state(node, &pr, &pw, &ph, &pe)) {
                                can_read = pr || ph;
                            }
                        }
                        // Console opened by name (the X server's /dev/tty0)
                        else if (strncmp(node->name, "tty", 3) == 0) {
                            can_read = tty_has_input();
                        }
                        // Sockets
                        else if (node->ops == &eventfd_vfs_ops) {
                            can_read = eventfd_readable(node);
                        } else if (node->ops == &inet_socket_vfs_ops && node->ptr) {
                            can_read = (sock_poll(inet_sock_id(node)) & (SOCK_POLLIN | SOCK_POLLERR | SOCK_POLLHUP)) != 0;
                        } else if (node->ops == &unix_socket_vfs_ops && node->ptr) {
                            can_read = unix_socket_can_read((unix_socket_t *)node->ptr);
                        }
                        // Mouse (/dev/mouse, /dev/psaux, /dev/input/mice)
                        else if (node->ops == &g_mousedev_fops || node->ops == &g_evdev_mouse_fops) {
                            can_read = evdev_mouse_can_read();
                        }
                        else {
                            bool hup = false, err = false, w = false;
                            if (pipe_poll_state(node, &can_read, &w, &hup, &err)) {
                                can_read = can_read || hup;
                            }
                        }
                    }
                }

                if (can_read) {
                    if (rfds) rfds[byte] |= (1 << bit);
                    ready++;
                }
            }

            // 2. Check Write Readiness
            if (orig_wfds[byte] & (1 << bit)) {
                bool can_write = false;

                if (fd == 1 || fd == 2) {
                    can_write = true;
                } else if (current_task && current_task->process && fd < MAX_OPEN_FILES) {
                    vfs_node_t *node = current_task->process->files[fd];
                    if (node) {
                        if (pty_is_master_node(node) || pty_is_slave_node(node)) {
                            bool pr = false, pw = false, ph = false, pe = false;
                            if (pty_poll_state(node, &pr, &pw, &ph, &pe)) {
                                can_write = pw && !ph;
                            }
                        } else if (node->ops == &inet_socket_vfs_ops && node->ptr) {
                            can_write = (sock_poll(inet_sock_id(node)) & (SOCK_POLLOUT | SOCK_POLLERR)) != 0;
                        } else if (node->ops == &unix_socket_vfs_ops && node->ptr) {
                            can_write = unix_socket_can_write((unix_socket_t *)node->ptr);
                        } else if (pipe_poll_state(node, &(bool){0}, &can_write, &(bool){0}, &(bool){0})) {
                            // pipe write end
                        } else if (!(node->flags & FS_SOCKET)) {
                            can_write = true; // regular files never block
                        }
                    }
                }

                if (can_write) {
                    if (wfds) wfds[byte] |= (1 << bit);
                    ready++;
                }
            }
        }

        // Return immediately if events are active
        if (ready > 0) {
            return ready;
        }

        // Return immediately if zero timeout
        if (timeout && timeout->tv_sec == 0 && timeout->tv_nsec == 0) {
            return 0;
        }

        if (timeout != NULL && (tick - start_tick) >= max_ticks) {
            return 0;
        }

        // Sleep until a producer wakes us (or two ticks pass)
        io_wait_prepare();
        sched_make_sleep(current_task, tick + 2);
        sched_yield();
        io_wait_done();
    }
}

static int64_t sys_sysinfo_handler(struct linux_sysinfo *info) {
    if (!info) return -EFAULT;
    struct linux_sysinfo kinfo;
    memset(&kinfo, 0, sizeof(struct linux_sysinfo));

    kinfo.uptime = (int64_t)(tick / TIMER_HZ);
    kinfo.totalram = pmm_get_total_memory();
    uint64_t used = pmm_get_used_memory();
    kinfo.freeram = (kinfo.totalram > used) ? (kinfo.totalram - used) : 0;
    kinfo.mem_unit = 1;
    kinfo.procs = 2; // Init + Current

    memcpy(info, &kinfo, sizeof(struct linux_sysinfo));
    return 0;
}

static int64_t sys_uname_handler(struct linux_utsname *buf) {
    if (!buf) return -EFAULT;
    memset(buf, 0, sizeof(struct linux_utsname));
    strcpy(buf->sysname, EQUANT_OS_NAME); // <-- Наше истинное имя!
    strcpy(buf->nodename, EQUANT_HOSTNAME);
    strcpy(buf->release, EQUANT_KERNEL_RELEASE);
    strcpy(buf->version, EQUANT_KERNEL_VERSION);
    strcpy(buf->machine, "x86_64");
    strcpy(buf->domainname, "localdomain");
    return 0;
}

static int64_t sys_getrusage_handler(int who, struct rusage *usage) {
    (void)who;
    if (!usage) return -EFAULT;
    memset(usage, 0, sizeof(struct rusage));
    if (current_task && current_task->process) {
        usage->ru_utime.tv_sec = current_task->process->utime / 100;
        usage->ru_utime.tv_usec = (current_task->process->utime % 100) * 10000;
        usage->ru_stime.tv_sec = current_task->process->stime / 100;
        usage->ru_stime.tv_usec = (current_task->process->stime % 100) * 10000;
    }
    usage->ru_maxrss = 4096;
    return 0;
}

static int64_t sys_times_handler(struct tms *buf) {
    if (!buf) return -EFAULT;
    if (current_task && current_task->process) {
        buf->tms_utime = current_task->process->utime;
        buf->tms_stime = current_task->process->stime;
        buf->tms_cutime = 0;
        buf->tms_cstime = 0;
    }
    return (int64_t)tick;
}

static int64_t sys_prlimit64_handler(int pid, int resource, const struct linux_rlimit *new_limit, struct linux_rlimit *old_limit) {
    (void)pid; (void)new_limit;
    if (old_limit) {
        if (resource == RLIMIT_NOFILE) {
            old_limit->rlim_cur = MAX_OPEN_FILES;
            old_limit->rlim_max = MAX_OPEN_FILES;
        } else if (resource == RLIMIT_STACK) {
            old_limit->rlim_cur = 8 * 1024 * 1024;
            old_limit->rlim_max = 8 * 1024 * 1024;
        } else {
            old_limit->rlim_cur = RLIM_INFINITY;
            old_limit->rlim_max = RLIM_INFINITY;
        }
    }
    return 0;
}

static int64_t sys_getpgid_handler(int pid) {
    if (!current_task || !current_task->process) return -ESRCH;
    if (pid == 0 || pid == (int)current_task->process->pid) {
        return current_task->process->pgid ? (int64_t)current_task->process->pgid : (int64_t)current_task->process->pid;
    }
    extern task_t *task_list;
    if (task_list) {
        task_t *curr = task_list;
        do {
            if (curr->process && (int)curr->process->pid == pid) {
                return curr->process->pgid ? (int64_t)curr->process->pgid : (int64_t)curr->process->pid;
            }
            curr = curr->next;
        } while (curr && curr != task_list);
    }
    return -ESRCH;
}

static int64_t sys_socket_handler(int domain, int type, int protocol) {
    (void)protocol;

    // SOCK_NONBLOCK / SOCK_CLOEXEC ride in the type argument
    uint32_t fd_flags = O_RDWR;
    if (type & 04000) fd_flags |= O_NONBLOCK;
    if (type & 02000000) fd_flags |= O_CLOEXEC;
    type &= 0xF;

    // 1. Local Unix Domain Sockets (X11 / IPC)
    if (domain == AF_UNIX) {
        unix_socket_t *sock = unix_socket_create(type);
        if (!sock) return -ENOMEM;

        vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
        if (!node) {
            unix_socket_close(sock);
            return -ENOMEM;
        }

        strcpy(node->name, "socket:unix");
        node->flags = FS_SOCKET;
        node->ops = &unix_socket_vfs_ops;
        node->ptr = (struct vfs_node *)sock;

        return alloc_fd(node, fd_flags);
    }

    // 2. IPv4 TCP (SOCK_STREAM) and UDP (SOCK_DGRAM) sockets
    if (domain == AF_INET) {
        if (type != SOCK_TYPE_STREAM && type != SOCK_TYPE_DGRAM) return -ESOCKTNOSUPPORT;
        int sock_id = sock_create(type);
        if (sock_id < 0) return sock_id;

        vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
        if (!node) {
            sock_close(sock_id);
            return -ENOMEM;
        }

        strcpy(node->name, "socket:inet");
        node->flags = FS_SOCKET;
        node->ops = &inet_socket_vfs_ops;
        node->ptr = (void *)(uintptr_t)(sock_id + 1);

        int fd = alloc_fd(node, fd_flags);
        if (fd < 0) {
            sock_close(sock_id);
            kfree(node);
        }
        return fd;
    }

    return -EAFNOSUPPORT;
}

static int64_t sys_bind_handler(int fd, const struct sockaddr_un *addr, uint32_t addrlen) {
    (void)addrlen;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES || !current_task->process->files[fd]) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    int sid = fd_inet_sock(fd);
    if (sid >= 0) {
        uint32_t ip;
        uint16_t port;
        int err = get_sockaddr_in(addr, addrlen, &ip, &port);
        if (err) return err;
        return sock_bind(sid, ip, port);
    }
    if (node->ops != &unix_socket_vfs_ops || !node->ptr) return -ENOTSOCK;

    return unix_socket_bind((unix_socket_t *)node->ptr, addr);
}

static int64_t sys_listen_handler(int fd, int backlog) {
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES || !current_task->process->files[fd]) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (fd_inet_sock(fd) >= 0) return -EOPNOTSUPP; // no TCP server sockets yet
    if (node->ops != &unix_socket_vfs_ops || !node->ptr) return -ENOTSOCK;

    return unix_socket_listen((unix_socket_t *)node->ptr, backlog);
}

static int64_t sys_accept_handler(int fd, struct sockaddr_un *addr, uint32_t *addrlen) {
    (void)addr; (void)addrlen;
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES || !current_task->process->files[fd]) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (node->ops != &unix_socket_vfs_ops || !node->ptr) return -ENOTSOCK;

    bool nonblock = (current_task->process->file_flags[fd] & O_NONBLOCK) != 0;

    unix_socket_t *client_sock = NULL;
    int err = unix_socket_accept((unix_socket_t *)node->ptr, &client_sock, nonblock);
    if (err < 0) return err;

    vfs_node_t *client_node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!client_node) {
        unix_socket_close(client_sock);
        return -ENOMEM;
    }

    strcpy(client_node->name, "socket:unix_client");
    client_node->flags = FS_FILE;
    client_node->ops = &unix_socket_vfs_ops;
    client_node->ptr = (struct vfs_node *)client_sock;

    int new_fd = alloc_fd(client_node, nonblock ? (O_RDWR | O_NONBLOCK) : O_RDWR);
    if (new_fd < 0) {
        kfree(client_node);
        unix_socket_close(client_sock);
        return new_fd;
    }

    return new_fd;
}

static int64_t sys_connect_handler(int fd, const struct sockaddr_un *addr, uint32_t addrlen) {
    if (!current_task || !current_task->process) return -EBADF;
    if (fd < 0 || fd >= MAX_OPEN_FILES || !current_task->process->files[fd]) return -EBADF;

    vfs_node_t *node = current_task->process->files[fd];
    if (!node || !node->ops) return -ENOTSOCK;

    // Handle AF_UNIX
    if (node->ops == &unix_socket_vfs_ops && node->ptr) {
        return unix_socket_connect((unix_socket_t *)node->ptr, addr);
    }

    // Handle AF_INET (TCP connect / UDP default destination)
    if (node->ops == &inet_socket_vfs_ops && node->ptr) {
        uint32_t ip;
        uint16_t port;
        int err = get_sockaddr_in(addr, addrlen, &ip, &port);
        if (err) return err;
        return sock_connect(inet_sock_id(node), ip, port, fd_nonblock(fd));
    }

    return -ENOTSOCK;
}

// ============================================================================
// Master Syscall Dispatcher Table
// ============================================================================

// Implementation of socketpair(AF_UNIX, SOCK_STREAM, 0, sv)
static int64_t sys_socketpair_handler(int domain, int type, int protocol, int sv[2]) {
    (void)protocol;
    if (domain != AF_UNIX) return -EAFNOSUPPORT;
    if (!sv || !validate_user_memory(sv, sizeof(int) * 2, true)) return -EFAULT;

    unix_socket_t *s1 = unix_socket_create(type);
    unix_socket_t *s2 = unix_socket_create(type);
    if (!s1 || !s2) {
        if (s1) unix_socket_close(s1);
        if (s2) unix_socket_close(s2);
        return -ENOMEM;
    }

    s1->peer = s2;
    s2->peer = s1;
    s1->state = UNIX_STATE_CONNECTED;
    s2->state = UNIX_STATE_CONNECTED;

    vfs_node_t *n1 = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    vfs_node_t *n2 = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!n1 || !n2) {
        if (n1) kfree(n1);
        if (n2) kfree(n2);
        unix_socket_close(s1);
        unix_socket_close(s2);
        return -ENOMEM;
    }

    strcpy(n1->name, "socketpair:0");
    n1->flags = FS_FILE;
    n1->ops = &unix_socket_vfs_ops;
    n1->ptr = (struct vfs_node *)s1;

    strcpy(n2->name, "socketpair:1");
    n2->flags = FS_FILE;
    n2->ops = &unix_socket_vfs_ops;
    n2->ptr = (struct vfs_node *)s2;

    int fd1 = alloc_fd(n1, O_RDWR);
    int fd2 = alloc_fd(n2, O_RDWR);
    if (fd1 < 0 || fd2 < 0) {
        if (fd1 >= 0) sys_close_handler(fd1);
        if (fd2 >= 0) sys_close_handler(fd2);
        return -EMFILE;
    }

    sv[0] = fd1;
    sv[1] = fd2;
    return 0;
}

// Fixed select handler handling struct timeval (microseconds)
static int64_t sys_select_handler(int nfds, void *rfds, void *wfds, void *efds, const struct linux_timeval *tv) {
    struct linux_timespec ts;
    struct linux_timespec *pts = NULL;
    if (tv) {
        ts.tv_sec = tv->tv_sec;
        ts.tv_nsec = tv->tv_usec * 1000ULL;
        pts = &ts;
    }
    return sys_pselect6_handler(nfds, rfds, wfds, efds, pts, NULL);
}

// Implementation of ppoll (syscall 271)
static int64_t sys_ppoll_handler(struct linux_pollfd *fds, uint64_t nfds, const struct linux_timespec *tmo_p, const void *sigmask, size_t sigsetsize) {
    (void)sigmask; (void)sigsetsize;
    int timeout_ms = -1;
    if (tmo_p) {
        timeout_ms = (int)(tmo_p->tv_sec * 1000 + tmo_p->tv_nsec / 1000000ULL);
    }
    return sys_poll_handler(fds, nfds, timeout_ms);
}


// Copy a NULL-terminated string vector (argv/envp) into one kernel block:
// the pointer array followed by the strings. *budget limits the total size.
static char **copy_string_vector(char *const *vec, int *out_count, size_t *budget) {
    int n = 0;
    size_t bytes = 0;
    if (vec) {
        while (vec[n]) {
            bytes += strlen(vec[n]) + 1 + sizeof(char *);
            n++;
            if (bytes > *budget) return NULL;
        }
    }
    bytes += sizeof(char *);
    if (bytes > *budget) return NULL;
    *budget -= bytes;

    char **out = (char **)kmalloc(bytes);
    if (!out) return NULL;
    char *strings = (char *)(out + n + 1);
    for (int i = 0; i < n; i++) {
        size_t len = strlen(vec[i]) + 1;
        memcpy(strings, vec[i], len);
        out[i] = strings;
        strings += len;
    }
    out[n] = NULL;
    *out_count = n;
    return out;
}

static int64_t sys_execve_handler(const char *filename, char *const argv[], char *const envp[], syscall_regs_t *regs) {
    if (!filename || !current_task || !current_task->process) return -EINVAL;

    char resolved[256];
    resolve_user_path(filename, resolved, sizeof(resolved));

    vfs_node_t *file = vfs_open(resolved, 0);
    if (!file) {
        char alt[256];
        snprintf(alt, sizeof(alt), "/bin/%s", filename);
        file = vfs_open(alt, 0);
        if (file) {
            strncpy(resolved, alt, sizeof(resolved) - 1);
        }
        if (!file) {
            snprintf(alt, sizeof(alt), "/bin/%s.elf", filename);
            file = vfs_open(alt, 0);
            if (file) strncpy(resolved, alt, sizeof(resolved) - 1);
        }
        if (!file) {
            snprintf(alt, sizeof(alt), "%s.elf", filename);
            file = vfs_open(alt, 0);
            if (file) strncpy(resolved, alt, sizeof(resolved) - 1);
        }
    }

    if (!file || (file->flags & FS_DIRECTORY)) {
        return -ENOENT;
    }

    uint8_t *file_buf = (uint8_t *)kmalloc(file->length);
    if (!file_buf) return -ENOMEM;

    if (vfs_read(file, 0, file->length, file_buf) <= 0) {
        kfree(file_buf);
        return -EIO;
    }

    // 1. Check for Shebang script execution (#!/bin/bash, #!/bin/sh)
    if (file->length >= 2 && file_buf[0] == '#' && file_buf[1] == '!') {
        char interp_line[128];
        size_t idx = 2;
        while (idx < file->length && (file_buf[idx] == ' ' || file_buf[idx] == '\t')) idx++;
        
        size_t l_idx = 0;
        while (idx < file->length && file_buf[idx] != '\n' && file_buf[idx] != '\r' && l_idx < sizeof(interp_line) - 1) {
            interp_line[l_idx++] = (char)file_buf[idx++];
        }
        interp_line[l_idx] = '\0';
        kfree(file_buf);

        char *interp_argv[18];
        int new_argc = 0;
        char *token = interp_line;
        while (*token) {
            while (*token == ' ') token++;
            if (!*token) break;
            interp_argv[new_argc++] = token;
            while (*token && *token != ' ') token++;
            if (*token) *token++ = '\0';
        }

        // Pass full resolved script path so interpreter finds it from any working directory
        interp_argv[new_argc++] = resolved;
        if (argv) {
            for (int i = 1; argv[i] != NULL && new_argc < 16; i++) {
                interp_argv[new_argc++] = argv[i];
            }
        }
        interp_argv[new_argc] = NULL;

        return sys_execve_handler(interp_argv[0], interp_argv, envp, regs);
    }

    // 2. Standard ELF Binary Loading: argv and envp move into kernel memory
    // before the old address space disappears
    int argc = 0, envc = 0;
    size_t budget = EXEC_ARG_MAX;
    char **exec_argv = copy_string_vector(argv, &argc, &budget);
    char **exec_envp = (exec_argv && envp) ? copy_string_vector(envp, &envc, &budget) : NULL;
    if (!exec_argv || (envp && !exec_envp)) {
        if (exec_argv) kfree(exec_argv);
        kfree(file_buf);
        return -E2BIG;
    }

    uint64_t new_entry = 0;
    uint64_t new_rsp = 0;
    uint64_t new_cr3 = 0;

    bool ok = elf_execve_replace(file_buf, file->length, argc, exec_argv, envc, exec_envp,
                                 &new_entry, &new_rsp, &new_cr3);
    kfree(file_buf);
    if (exec_envp) kfree(exec_envp);

    if (!ok) {
        kfree(exec_argv);
        return -ENOEXEC;
    }

    uint64_t old_cr3 = current_task->process->cr3;
    current_task->process->cr3 = new_cr3;

    __asm__ volatile("mov %0, %%cr3" : : "r"(new_cr3) : "memory");
    // A vfork/posix_spawn child runs on its parent's address space: never free it here
    if (current_task->process->vm_shared) {
        current_task->process->vm_shared = false;
    } else {
        vmm_destroy_address_space(old_cr3);
    }

    for (int fd = 0; fd < MAX_OPEN_FILES; fd++) {
        vfs_node_t *open_node = current_task->process->files[fd];
        if (!open_node) continue;
        if (strace_pid && (strace_pid == STRACE_ALL || strace_pid == current_task->process->pid)) {
            strace_log("[STRACE %lu] exec fd %d '%s' flags=0x%x refs=%u%s\n",
                       (unsigned long)current_task->process->pid, fd, open_node->name,
                       current_task->process->file_flags[fd], open_node->refcount,
                       (current_task->process->file_flags[fd] & O_CLOEXEC) ? " -> close" : "");
        }
        if (current_task->process->file_flags[fd] & O_CLOEXEC) {
            sys_close_handler(fd);
        }
    }

    process_set_exec_info(current_task->process, resolved, argc, exec_argv);
    kfree(exec_argv);

    // Initialize FPU/SSE control state for new binary
    task_init_fpu(current_task);
    fpu_restore(task_fpu_area(current_task));

    regs->rip = new_entry;
    regs->rcx = new_entry;
    regs->rsp = new_rsp;
    regs->cs = 0x23;
    regs->ss = 0x1B;
    regs->rflags = 0x202;
    regs->r11 = 0x202;

    regs->rax = 0;
    regs->rbx = 0;
    regs->rdx = 0;
    regs->rsi = 0;
    regs->rdi = 0;
    regs->rbp = 0;
    regs->r8  = 0;
    regs->r9  = 0;
    regs->r10 = 0;
    regs->r12 = 0;
    regs->r13 = 0;
    regs->r14 = 0;
    regs->r15 = 0;

    return 0;
}

static const char *get_syscall_name(uint64_t no) {
    switch (no) {
        case 0: return "read";
        case 1: return "write";
        case 2: return "open";
        case 3: return "close";
        case 4: return "stat";
        case 5: return "fstat";
        case 6: return "lstat";
        case 7: return "poll";
        case 8: return "lseek";
        case 9: return "mmap";
        case 10: return "mprotect";
        case 11: return "munmap";
        case 12: return "brk";
        case 13: return "rt_sigaction";
        case 14: return "rt_sigprocmask";
        case 15: return "rt_sigreturn";
        case 16: return "ioctl";
        case 17: return "pread64";
        case 18: return "pwrite64";
        case 19: return "readv";
        case 20: return "writev";
        case 21: return "access";
        case 22: return "pipe";
        case 23: return "select";
        case 24: return "sched_yield";
        case 25: return "mremap";
        case 29: return "shmget";
        case 30: return "shmat";
        case 31: return "shmctl";
        case 32: return "dup";
        case 33: return "dup2";
        case 35: return "nanosleep";
        case 36: return "getitimer";
        case 38: return "setitimer";
        case 39: return "getpid";
        case 41: return "socket";
        case 42: return "connect";
        case 43: return "accept";
        case 44: return "sendto";
        case 45: return "recvfrom";
        case 49: return "bind";
        case 50: return "listen";
        case 56: return "clone";
        case 57: return "fork";
        case 59: return "execve";
        case 60: return "exit";
        case 61: return "wait4";
        case 62: return "kill";
        case 63: return "uname";
        case 67: return "shmdt";
        case 72: return "fcntl";
        case 79: return "getcwd";
        case 80: return "chdir";
        case 83: return "mkdir";
        case 86: return "link";
        case 87: return "unlink";
        case 96: return "gettimeofday";
        case 97: return "getrlimit";
        case 98: return "getrusage";
        case 99: return "sysinfo";
        case 128: return "rt_sigtimedwait";
        case 104: return "getgid";
        case 105: return "setuid";
        case 106: return "setgid";
        case 107: return "geteuid";
        case 108: return "getegid";
        case 273: return "set_robust_list";
        case 288: return "accept4";
        case 334: return "rseq";
        case 158: return "arch_prctl";
        case 186: return "gettid";
        case 202: return "futex";
        case 203: return "sched_setaffinity";
        case 204: return "sched_getaffinity";
        case 217: return "getdents64";
        case 218: return "set_tid_address";
        case 221: return "fadvise64";
        case 228: return "clock_gettime";
        case 231: return "exit_group";
        case 257: return "openat";
        case 258: return "mkdirat";
        case 262: return "newfstatat";
        case 263: return "unlinkat";
        case 265: return "linkat";
        case 268: return "fchmodat";
        case 269: return "faccessat";
        case 270: return "pselect6";
        case 292: return "dup3";
        case 293: return "pipe2";
        case 302: return "prlimit64";
        default: return "unknown";
    }
}

void syscall_handler(void *regs_ptr) {
    extern void lockdiag_on_syscall(void);
    lockdiag_on_syscall();
    syscall_regs_t *regs = (syscall_regs_t *)regs_ptr;
    uint64_t syscall_no = regs->rax;
    int64_t ret = -ENOSYS;

#if STRACE_DEBUG_ENABLED
    uint32_t pid = (current_task && current_task->process) ? (uint32_t)current_task->process->pid : 0;
    const char *name = get_syscall_name(syscall_no);

    bool quiet = strace_pid == 0 ||
                 (strace_pid != STRACE_ALL && strace_pid != pid) ||
                 (syscall_no == SYS_CLOCK_GETTIME) ||
                 (syscall_no == SYS_MMAP) || (syscall_no == SYS_MUNMAP) ||
                 (syscall_no == SYS_MPROTECT) || (syscall_no == SYS_RT_SIGRETURN) ||
                 (syscall_no == SYS_WRITEV) || (syscall_no == SYS_RT_SIGPROCMASK);

    if (!quiet) {
        strace_log("[STRACE %u] > %s(%d) args=(0x%llx, 0x%llx, 0x%llx)\n",
                   pid, name, (int)syscall_no, regs->rdi, regs->rsi, regs->rdx);
    }
#endif

    switch (syscall_no) {
        case SYS_READ:
            ret = sys_read_handler((int)regs->rdi, (void *)regs->rsi, (size_t)regs->rdx);
            break;
        case SYS_WRITE:
            ret = sys_write_handler((int)regs->rdi, (const void *)regs->rsi, (size_t)regs->rdx);
            break;
        case SYS_OPEN:
            ret = sys_openat_handler(AT_FDCWD, (const char *)regs->rdi, (int)regs->rsi, (int)regs->rdx);
            break;
        case SYS_CLOSE:
            ret = sys_close_handler((int)regs->rdi);
            break;
        case SYS_STAT:
        case SYS_LSTAT:
            ret = sys_stat_handler((const char *)regs->rdi, (struct linux_stat *)regs->rsi);
            break;
        case SYS_FSTAT:
            ret = sys_fstat_handler((int)regs->rdi, (struct linux_stat *)regs->rsi);
            break;
        case SYS_POLL:
            ret = sys_poll_handler((struct linux_pollfd *)regs->rdi, regs->rsi, (int)regs->rdx);
            break;
        case SYS_LSEEK:
            ret = sys_lseek_handler((int)regs->rdi, (int64_t)regs->rsi, (int)regs->rdx);
            break;
        case SYS_MMAP:
            ret = sys_mmap_handler(regs->rdi, (size_t)regs->rsi, (int)regs->rdx, (int)regs->r10, (int)regs->r8, (int64_t)regs->r9);
            break;
        case SYS_MPROTECT:
            ret = sys_mprotect_handler(regs->rdi, (size_t)regs->rsi, (int)regs->rdx);
            break;
        case SYS_MUNMAP:
            ret = sys_munmap_handler(regs->rdi, (size_t)regs->rsi);
            break;
        case SYS_BRK:
            ret = sys_brk_handler(regs->rdi);
            break;
        case SYS_RT_SIGACTION:
            ret = sys_rt_sigaction_handler((int)regs->rdi, (const struct linux_sigaction *)regs->rsi, (struct linux_sigaction *)regs->rdx, (size_t)regs->r10);
            break;
        case SYS_RT_SIGPROCMASK:
            ret = sys_rt_sigprocmask_handler((int)regs->rdi, (const uint64_t *)regs->rsi, (uint64_t *)regs->rdx, (size_t)regs->r10);
            break;
        case SYS_RT_SIGRETURN:
            ret = sys_rt_sigreturn_handler(regs);
            break;
        case SYS_IOCTL:
            ret = sys_ioctl_handler((int)regs->rdi, (uint32_t)regs->rsi, (void *)regs->rdx);
            break;
        case SYS_PREAD64:
            ret = sys_pread64_handler((int)regs->rdi, (void *)regs->rsi, (size_t)regs->rdx, (int64_t)regs->r10);
            break;
        case SYS_PWRITE64:
            ret = sys_pwrite64_handler((int)regs->rdi, (const void *)regs->rsi, (size_t)regs->rdx, (int64_t)regs->r10);
            break;
        case SYS_READV:
            ret = sys_readv_handler((int)regs->rdi, (const struct iovec *)regs->rsi, (int)regs->rdx);
            break;
        case SYS_WRITEV:
            ret = sys_writev_handler((int)regs->rdi, (const struct iovec *)regs->rsi, (int)regs->rdx);
            break;
        case SYS_ACCESS:
            ret = sys_access_handler((const char *)regs->rdi, (int)regs->rsi);
            break;
        case SYS_PIPE:
            ret = sys_pipe2_handler((int *)regs->rdi, 0);
            break;
        case SYS_SELECT:
            ret = sys_select_handler((int)regs->rdi, (void *)regs->rsi, (void *)regs->rdx, 
                                     (void *)regs->r10, (const struct linux_timeval *)regs->r8);
            break;
        case SYS_PSELECT6:
            ret = sys_pselect6_handler((int)regs->rdi, (void *)regs->rsi, (void *)regs->rdx, 
                                       (void *)regs->r10, (const struct linux_timespec *)regs->r8, (const void *)regs->r9);
            break;
        case SYS_ACCEPT:
        case SYS_ACCEPT4:
            ret = sys_accept_handler((int)regs->rdi, (struct sockaddr_un *)regs->rsi, (uint32_t *)regs->rdx);
            break;
        case SYS_SIGALTSTACK:
            ret = 0;
            break;
        case SYS_READLINK:
            ret = sys_readlink_handler((const char *)regs->rdi, (char *)regs->rsi, (size_t)regs->rdx);
            break;
        case SYS_READLINKAT:
            ret = sys_readlink_handler((const char *)regs->rsi, (char *)regs->rdx, (size_t)regs->r10);
            break;
        case SYS_PPOLL:
            ret = sys_ppoll_handler((struct linux_pollfd *)regs->rdi, regs->rsi, 
                                    (const struct linux_timespec *)regs->rdx, (const void *)regs->r10, (size_t)regs->r8);
            break;
        case SYS_SOCKETPAIR:
            ret = sys_socketpair_handler((int)regs->rdi, (int)regs->rsi, (int)regs->rdx, (int *)regs->r10);
            break;
        case SYS_SCHED_YIELD:
            sched_yield();
            ret = 0;
            break;
        case SYS_SENDMSG:
            ret = sys_sendmsg_handler((int)regs->rdi, (const struct msghdr *)regs->rsi, (int)regs->rdx);
            break;
        case SYS_RECVMSG:
            ret = sys_recvmsg_handler((int)regs->rdi, (struct msghdr *)regs->rsi, (int)regs->rdx);
            break;
        case SYS_SETSOCKOPT:
            ret = sys_setsockopt_handler((int)regs->rdi, (int)regs->rsi, (int)regs->rdx, (const void *)regs->r10, (uint32_t)regs->r8);
            break;
        case SYS_GETSOCKOPT:
            ret = sys_getsockopt_handler((int)regs->rdi, (int)regs->rsi, (int)regs->rdx, (void *)regs->r10, (uint32_t *)regs->r8);
            break;
        case SYS_GETPEERNAME:
            ret = sys_getpeername_handler((int)regs->rdi, (struct sockaddr_un *)regs->rsi, (uint32_t *)regs->rdx);
            break;
        case SYS_GETSOCKNAME:
            ret = sys_getsockname_handler((int)regs->rdi, (struct sockaddr_un *)regs->rsi, (uint32_t *)regs->rdx);
            break;
        case SYS_SHUTDOWN:
            ret = sys_shutdown_handler((int)regs->rdi, (int)regs->rsi);
            break;
        case SYS_MREMAP:
            ret = sys_mremap_handler(regs->rdi, (size_t)regs->rsi, (size_t)regs->rdx, (int)regs->r10);
            break;
        case SYS_MSYNC:
        case SYS_MINCORE:
        case SYS_MADVISE:
            ret = 0;
            break;
        case SYS_DUP:
            ret = sys_dup_handler((int)regs->rdi);
            break;
        case SYS_DUP2:
            ret = sys_dup2_handler((int)regs->rdi, (int)regs->rsi);
            break;
            
        case SYS_NANOSLEEP:
            ret = sys_nanosleep_handler((const struct linux_timespec *)regs->rdi, (struct linux_timespec *)regs->rsi);
            break;
        case SYS_GETPID:
            ret = current_task ? current_task->process->pid : 1;
            break;
        case SYS_SOCKET:
            ret = sys_socket_handler((int)regs->rdi, (int)regs->rsi, (int)regs->rdx);
            break;
        case SYS_GETRANDOM: {
            void *rbuf = (void *)regs->rdi;
            size_t rlen = (size_t)regs->rsi;
            if (rlen > 33554431) rlen = 33554431;
            if (rlen && !validate_user_memory(rbuf, rlen, true)) {
                ret = -EFAULT;
                break;
            }
            random_fill(rbuf, rlen);
            ret = (int64_t)rlen;
            break;
        }
        case SYS_EVENTFD:
        case SYS_EVENTFD2: {
            int efd_flags = (syscall_no == SYS_EVENTFD2) ? (int)regs->rsi : 0;
            vfs_node_t *efd = eventfd_create((uint32_t)regs->rdi, efd_flags);
            if (!efd) {
                ret = -ENOMEM;
                break;
            }
            uint32_t fl = O_RDWR;
            if (efd_flags & 04000) fl |= O_NONBLOCK;
            if (efd_flags & 02000000) fl |= O_CLOEXEC;
            ret = alloc_fd(efd, fl);
            if (ret < 0) vfs_close(efd);
            break;
        }
        case SYS_BIND:
            ret = sys_bind_handler((int)regs->rdi, (const struct sockaddr_un *)regs->rsi, (uint32_t)regs->rdx);
            break;
        case SYS_LISTEN:
            ret = sys_listen_handler((int)regs->rdi, (int)regs->rsi);
            break;
        case SYS_LINK:
            ret = sys_link_handler((const char *)regs->rdi, (const char *)regs->rsi);
            break;
        case SYS_LINKAT:
            ret = sys_link_handler((const char *)regs->rsi, (const char *)regs->r10);
            break;
        case SYS_CONNECT:
            ret = sys_connect_handler((int)regs->rdi, (const struct sockaddr_un *)regs->rsi, (uint32_t)regs->rdx);
            break;
        case SYS_SENDTO:
            ret = sys_sendto_handler((int)regs->rdi, (const void *)regs->rsi, (size_t)regs->rdx,
                                     (int)regs->r10, (const void *)regs->r8, (uint32_t)regs->r9);
            break;
        case SYS_GETITIMER:
        case SYS_SETITIMER:
            ret = 0; // Pretend interval timer is set
            break;
        case SYS_RECVFROM:
            ret = sys_recvfrom_handler((int)regs->rdi, (void *)regs->rsi, (size_t)regs->rdx,
                                       (int)regs->r10, (void *)regs->r8, (uint32_t *)regs->r9);
            break;
        case SYS_CLONE:
            ret = sys_clone_handler(regs->rdi, regs->rsi, (int *)regs->rdx, (int *)regs->r10, regs->r8, regs);
            break;
        case SYS_FORK:
        case SYS_VFORK:
            ret = sys_clone_handler(SIGCHLD, 0, NULL, NULL, 0, regs);
            break;
        case SYS_SET_ROBUST_LIST:
            ret = 0;
            break;
        case SYS_RSEQ:
            ret = -ENOSYS;
            break;
        case SYS_EXECVE:
            ret = sys_execve_handler((const char *)regs->rdi, (char *const *)regs->rsi, (char *const *)regs->rdx, regs);
            break;
        case SYS_EXIT_GROUP:
            // Every other thread of the process stops here and now
            if (current_task && current_task->process) {
                extern task_t *task_list;
                task_t *t = task_list;
                if (t) do {
                    if (t != current_task && t->process == current_task->process &&
                        t->state != TASK_STATE_ZOMBIE) {
                        t->state = TASK_STATE_ZOMBIE;
                        t->running = false;
                        sched_forget(t);
                    }
                    t = t->next;
                } while (t && t != task_list);
            }
            ret = sys_exit_handler((int)regs->rdi);
            break;
        case SYS_EXIT:
            ret = sys_exit_handler((int)regs->rdi);
            break;
        case SYS_WAIT4:
            ret = sys_wait4_handler((int)regs->rdi, (int *)regs->rsi, (int)regs->rdx);
            break;
        case SYS_KILL:
            ret = sys_kill_handler((int)regs->rdi, (int)regs->rsi);
            break;
        case SYS_TKILL:
            ret = sys_tkill_handler(0, (int)regs->rdi, (int)regs->rsi);
            break;
        case SYS_TGKILL:
            ret = sys_tkill_handler((int)regs->rdi, (int)regs->rsi, (int)regs->rdx);
            break;
        case SYS_UNAME:
            ret = sys_uname_handler((struct linux_utsname *)regs->rdi);
            break;
        case SYS_EQUANT_DNS: {
            const char *hostname = (const char *)regs->rdi;
            uint32_t *out_ip = (uint32_t *)regs->rsi;
            if (!hostname || !out_ip) {
                ret = -EFAULT;
                break;
            }

            net_interface_t *iface = net_get_primary_interface();
            if (!iface) {
                ret = -ENETDOWN;
                break;
            }

            uint32_t resolved = 0;

            // Try up to 3 times (standard DNS client behavior)
            for (int attempt = 0; attempt < 3 && resolved == 0; attempt++) {
                dns_query(iface, hostname, 0x0A000203);

                // Sleep between checks: a bare sched_yield() keeps interrupts off,
                // so the tick never advances and a late reply hangs the system
                uint32_t start_t = tick;
                while (tick - start_t < TIMER_HZ) { // 1 second per attempt
                    rtl8139_poll();
                    resolved = dns_get_result(hostname);
                    if (resolved != 0) break;
                    sched_make_sleep(current_task, tick + 1);
                    sched_yield();
                }
            }

            if (resolved != 0) {
                *out_ip = resolved;
                ret = 0;
            } else {
                ret = -ETIMEDOUT;
            }
            break;
        }
        case SYS_FCNTL:
            ret = sys_fcntl_handler((int)regs->rdi, (int)regs->rsi, regs->rdx);
            break;
        case SYS_TRUNCATE:
            ret = sys_truncate_handler((const char *)regs->rdi, (int64_t)regs->rsi);
            break;
        case SYS_FTRUNCATE:
            ret = sys_ftruncate_handler((int)regs->rdi, (int64_t)regs->rsi);
            break;
        case SYS_GETCWD:
            ret = sys_getcwd_handler((char *)regs->rdi, (size_t)regs->rsi);
            break;
        case SYS_CHDIR:
            ret = sys_chdir_handler((const char *)regs->rdi);
            break;
        case SYS_RENAME:
            ret = sys_renameat_handler(AT_FDCWD, (const char *)regs->rdi, AT_FDCWD, (const char *)regs->rsi);
            break;
        case SYS_MKDIR:
            ret = sys_mkdirat_handler(AT_FDCWD, (const char *)regs->rdi, (int)regs->rsi);
            break;
        case SYS_RMDIR:
        case SYS_UNLINK:
            ret = sys_unlinkat_handler(AT_FDCWD, (const char *)regs->rdi, 0);
            break;
        case SYS_CHMOD:
            ret = sys_chmod_handler((const char *)regs->rdi, (int)regs->rsi);
            break;
        case SYS_FCHMOD:
            ret = 0;
            break;
        case SYS_CHOWN:
            ret = sys_chown_handler((const char *)regs->rdi, (int)regs->rsi, (int)regs->rdx);
            break;
        case SYS_FCHOWN:
            ret = 0;
            break;
        case SYS_UMASK:
            ret = sys_umask_handler((int)regs->rdi);
            break;
        case SYS_GETTIMEOFDAY:
            ret = sys_gettimeofday_handler((struct linux_timeval *)regs->rdi, (struct linux_timezone *)regs->rsi);
            break;
        case SYS_GETRLIMIT:
            ret = sys_prlimit64_handler(0, (int)regs->rdi, NULL, (struct linux_rlimit *)regs->rsi);
            break;
        case SYS_GETRUSAGE:
            ret = sys_getrusage_handler((int)regs->rdi, (struct rusage *)regs->rsi);
            break;
        case SYS_SYSINFO:
            ret = sys_sysinfo_handler((struct linux_sysinfo *)regs->rdi);
            break;
        case SYS_TIMES:
            ret = sys_times_handler((struct tms *)regs->rdi);
            break;
        case SYS_SHMGET:
            ret = sys_shmget_handler((uint64_t)regs->rdi, (size_t)regs->rsi, (int)regs->rdx);
            break;
        case SYS_SHMAT:
            ret = sys_shmat_handler((int)regs->rdi, (uint64_t)regs->rsi, (int)regs->rdx);
            break;
        case SYS_SHMDT:
            ret = sys_shmdt_handler((uint64_t)regs->rdi);
            break;
        case SYS_SHMCTL:
            ret = sys_shmctl_handler((int)regs->rdi, (int)regs->rsi, (void *)regs->rdx);
            break;
        case SYS_GETUID:
        case SYS_GETEUID:
            ret = (current_task && current_task->process) ? (int64_t)current_task->process->uid : 0;
            break;
        case SYS_GETGID:
        case SYS_GETEGID:
            ret = (current_task && current_task->process) ? (int64_t)current_task->process->gid : 0;
            break;
        case SYS_GETPPID:
            ret = (current_task && current_task->process) ? (int64_t)current_task->process->parent_pid : 1;
            break;
        case SYS_GETPGID:
            ret = sys_getpgid_handler((int)regs->rdi);
            break;
        case SYS_GETPGRP:
            ret = sys_getpgid_handler(0);
            break;
        case SYS_SETPGID: {
            int pid = (int)regs->rdi;
            int pgid = (int)regs->rsi;
            if (current_task && current_task->process) {
                if (pid == 0) pid = (int)current_task->process->pid;
                if (pgid == 0) pgid = pid;
                current_task->process->pgid = (uint64_t)pgid;
            }
            ret = 0;
            break;
        }
        case SYS_SETSID:
            if (current_task && current_task->process) {
                current_task->process->pgid = current_task->process->pid;
                current_task->process->controlling_tty = NULL;
                ret = (int64_t)current_task->process->pid;
            } else {
                ret = 1;
            }
            break;
        case SYS_ARCH_PRCTL:
            ret = sys_arch_prctl_handler((int)regs->rdi, regs->rsi);
            break;
        case SYS_GETTID:
            ret = current_task ? current_task->id : 1;
            break;
        case SYS_FUTEX:
            ret = sys_futex_handler((uint32_t *)regs->rdi, (int)regs->rsi, (uint32_t)regs->rdx, (const struct linux_timespec *)regs->r10, (uint32_t *)regs->r8, (uint32_t)regs->r9);
            break;
        case 128: { // rt_sigtimedwait(set, info, timeout, sigsetsize)
            const struct linux_timespec *ts = (const struct linux_timespec *)regs->rdx;
            uint64_t ticks = 60000; // 10 min sleep if timeout == NULL (sigwait)
            if (ts && validate_user_memory(ts, sizeof(*ts), false)) {
                ticks = (uint64_t)ts->tv_sec * 100 + (uint64_t)ts->tv_nsec / 10000000ULL;
            }
            if (ticks > 0) {
                sched_make_sleep(current_task, tick + ticks);
                sched_yield();
            }
            ret = -EAGAIN;
            break;
        }
        case 130: { // rt_sigsuspend(mask, sigsetsize)
            uint64_t wait_mask = 0;
            const uint64_t *umask = (const uint64_t *)regs->rdi;
            if (umask && validate_user_memory(umask, sizeof(uint64_t), false)) {
                wait_mask = *umask;
            }
            uint64_t old_mask = current_task ? current_task->sigmask : 0;
            if (current_task) {
                current_task->sigmask = wait_mask;
            }
            while (current_task && (current_task->sigpending & ~wait_mask) == 0) {
                sched_block(current_task);
                sched_yield();
            }
            if (current_task) {
                current_task->saved_sigmask = old_mask;
                current_task->has_saved_sigmask = true;
            }
            ret = -EINTR;
            break;
        }
        case 203: // sched_setaffinity(pid, cpusetsize, mask)
            ret = 0;
            break;
        case 204: { // sched_getaffinity(pid, cpusetsize, mask)
            size_t cpusetsize = (size_t)regs->rsi;
            uint8_t *mask = (uint8_t *)regs->rdx;
            if (cpusetsize == 0) {
                ret = -EINVAL;
            } else if (!mask || !validate_user_memory(mask, cpusetsize, true)) {
                ret = -EFAULT;
            } else {
                memset(mask, 0, cpusetsize);
                mask[0] = 0x01; // single online CPU
                ret = (cpusetsize < sizeof(uint64_t)) ? (int64_t)cpusetsize : (int64_t)sizeof(uint64_t);
            }
            break;
        }
        case SYS_GETDENTS64:
            ret = sys_getdents64_handler((int)regs->rdi, (void *)regs->rsi, (size_t)regs->rdx);
            break;
        case SYS_SET_TID_ADDRESS:
            if (current_task) {
                current_task->clear_child_tid = regs->rdi;
            }
            ret = current_task ? current_task->id : 1;
            break;
        case SYS_CLOCK_GETTIME:
            ret = sys_clock_gettime_handler((int)regs->rdi, (struct linux_timespec *)regs->rsi);
            break;
        case SYS_FADVISE64:
            // posix_fadvise advisory hint: successfully accept and ignore
            ret = 0;
            break;
        case SYS_OPENAT:
            ret = sys_openat_handler((int)regs->rdi, (const char *)regs->rsi, (int)regs->rdx, (int)regs->r10);
            break;
        case SYS_MKDIRAT:
            ret = sys_mkdirat_handler((int)regs->rdi, (const char *)regs->rsi, (int)regs->rdx);
            break;
        case SYS_NEWFSTATAT:
            ret = sys_stat_handler((const char *)regs->rsi, (struct linux_stat *)regs->rdx);
            break;
        case SYS_UNLINKAT:
            ret = sys_unlinkat_handler((int)regs->rdi, (const char *)regs->rsi, (int)regs->rdx);
            break;
        case SYS_RENAMEAT:
            ret = sys_renameat_handler((int)regs->rdi, (const char *)regs->rsi, (int)regs->rdx, (const char *)regs->r10);
            break;
        case SYS_FACCESSAT:
        case SYS_FACCESSAT2:
            ret = sys_access_handler((const char *)regs->rsi, (int)regs->rdx);
            break;
        case SYS_GETPRIORITY:
            ret = 20; // kernel encoding of nice 0 (20 - nice)
            break;
        case SYS_SETPRIORITY:
            ret = 0;  // single priority level: accepted and ignored
            break;
        case SYS_STATFS:
        case SYS_FSTATFS: {
            // struct statfs: one big RAM-backed filesystem is a good enough answer
            uint64_t *st = (uint64_t *)regs->rsi;
            if (!st || !validate_user_memory(st, 120, true)) {
                ret = -EFAULT;
                break;
            }
            memset(st, 0, 120);
            uint64_t total = pmm_get_total_memory() / PAGE_SIZE;
            uint64_t used = pmm_get_used_memory() / PAGE_SIZE;
            st[0] = 0x858458f6;               // f_type: RAMFS_MAGIC
            st[1] = PAGE_SIZE;                // f_bsize
            st[2] = total;                    // f_blocks
            st[3] = total > used ? total - used : 0; // f_bfree
            st[4] = st[3];                    // f_bavail
            st[5] = 65536;                    // f_files
            st[6] = 65536;                    // f_ffree
            st[8] = 255;                      // f_namelen
            st[9] = PAGE_SIZE;                // f_frsize
            ret = 0;
            break;
        }
        case SYS_DUP3:
            ret = sys_dup3_handler((int)regs->rdi, (int)regs->rsi, (int)regs->rdx);
            break;
        case SYS_PIPE2:
            ret = sys_pipe2_handler((int *)regs->rdi, (int)regs->rsi);
            break;
        case SYS_PRLIMIT64:
            ret = sys_prlimit64_handler((int)regs->rdi, (int)regs->rsi, (const struct linux_rlimit *)regs->rdx, (struct linux_rlimit *)regs->r10);
            break;
        case SYS_EQUANT_KDIAG: {
        const char *user_cmd = (const char *)regs->rdi;
        if (!user_cmd) {
            ret = -EFAULT;
            break;
        }
        if (strncmp(user_cmd, "strace", 6) == 0) {
            const char *arg = user_cmd + 6;
            while (*arg == ' ') arg++;
            if (strncmp(arg, "all", 3) == 0) {
                strace_pid = STRACE_ALL;
            } else {
                uint64_t v = 0;
                while (*arg >= '0' && *arg <= '9') v = v * 10 + (uint64_t)(*arg++ - '0');
                strace_pid = v;
            }
            ret = 0;
            break;
        }
        // Execute cleanly without spilling the kernel prompt into Bash
        shell_execute_diag(user_cmd);
        ret = 0;
        break;
    }
        default: {
            // Report each missing syscall once: the usual reason a port misbehaves
            static uint8_t reported[64];
            uint64_t nr = syscall_no;
            if (nr < 512 && !(reported[nr / 8] & (1u << (nr % 8)))) {
                reported[nr / 8] |= (uint8_t)(1u << (nr % 8));
                char msg[96];
                snprintf(msg, sizeof(msg), "[SYSCALL] unimplemented syscall %lu (pid %lu)\n",
                         (unsigned long)nr,
                         (unsigned long)(current_task && current_task->process ? current_task->process->pid : 0));
                serial_puts(COM1, msg);
            }
            ret = -ENOSYS;
            break;
        }
    }

    regs->rax = (uint64_t)ret;
    if (current_task && current_task->sigpending) {
        signal_deliver_pending_syscall(regs);
    }

    #if STRACE_DEBUG_ENABLED
    if (!quiet) {
        strace_log("[STRACE %u] < %s = %lld (0x%llx)\n",
                   pid, name, (long long)ret, (unsigned long long)ret);
    }
#endif
}

void init_syscalls(void) {
    // Prefer syscall/sysret fast path when available, keep int 0x80/0x81
    // as legacy fallback (IDT setup in init_idt is unconditional).
    uint32_t a = 0, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000), "c"(0));
    bool has_syscall = false;
    if (a >= 0x80000001) {
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001), "c"(0));
        // CPUID.80000001H:EDX[11] = SYSCALL/SYSRET support
        if (d & (1u << 11))
            has_syscall = true;
    }

    if (!has_syscall) {
        g_syscall_sysret_enabled = false;
        serial_puts(COM1, "[SYSCALL] SYSCALL/SYSRET not supported, using int 0x80 legacy path\n");
        return;
    }

    uint64_t efer = read_msr(0xC0000080);
    write_msr(0xC0000080, efer | 1); // SCE (Syscall Enable)

    uint64_t star = ((uint64_t)0x10 << 48) | ((uint64_t)0x08 << 32);
    write_msr(0xC0000081, star);

    write_msr(0xC0000082, (uint64_t)syscall_entry_asm);

    // Standard Linux x86_64 Syscall FMASK:
    // Clears TF (0x100), IF (0x200), DF (0x400), IOPL (0x3000), NT (0x4000), AC (0x40000)
    write_msr(0xC0000084, 0x257FD5);

    g_syscall_sysret_enabled = true;
    serial_puts(COM1, "[SYSCALL] fast path syscall/sysret enabled, int 0x80 kept as fallback\n");
}

static int __init init_syscalls_initcall(void) {
    init_syscalls();
    return 0;
}
arch_initcall(init_syscalls_initcall);