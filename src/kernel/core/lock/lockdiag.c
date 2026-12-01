#include "lockdiag.h"
#include "../../drivers/serial/serial.h"
#include "../../proc/task.h"
#include "../../proc/sched.h"
#include "../../../libs/string.h"
#include "../../misc/timer.h"

static volatile uint64_t last_switch_tick = 0;
static volatile uint64_t last_user_tick = 0;
static volatile uint64_t last_dump_tick = 0;
static volatile uint64_t kernel_stall_ticks = 0;

void lockdiag_on_switch(void) {
    last_switch_tick = tick;
}

void lockdiag_on_syscall(void) {
    // Syscall entry from user mode means userspace was making forward progress
    last_user_tick = tick;
    kernel_stall_ticks = 0;
}

static const char *task_state_str(task_state_t s) {
    switch (s) {
        case TASK_STATE_RUNNABLE: return "RUNNABLE";
        case TASK_STATE_BLOCKED:  return "BLOCKED ";
        case TASK_STATE_SLEEPING: return "SLEEPING";
        case TASK_STATE_ZOMBIE:   return "ZOMBIE  ";
        default:                  return "UNKNOWN ";
    }
}

void lockdiag_dump_tasks(const char *reason, cpu_state_t *irq_state) {
    char buf[32];
    serial_puts(COM1, "\n================ [LOCKDIAG: ");
    serial_puts(COM1, reason ? reason : "DUMP");
    serial_puts(COM1, "] ================\n");
    serial_puts(COM1, "tick="); itoa(tick, 10, buf); serial_puts(COM1, buf);
    if (irq_state) {
        serial_puts(COM1, " irq_cs=0x"); itoa_hex(irq_state->cs, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " irq_rip=0x"); itoa_hex(irq_state->rip, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " irq_rsp=0x"); itoa_hex(irq_state->user_rsp, buf); serial_puts(COM1, buf);
    }
    if (current_task) {
        serial_puts(COM1, " cur_tid="); itoa(current_task->id, 10, buf); serial_puts(COM1, buf);
        if (current_task->process) {
            serial_puts(COM1, " cur_pid="); itoa(current_task->process->pid, 10, buf); serial_puts(COM1, buf);
        }
    }
    serial_puts(COM1, "\n");

    // Kernel RBP backtrace if interrupted in Ring 0
    if (irq_state && irq_state->cs == 0x08) {
        serial_puts(COM1, "Kernel BT:");
        uint64_t rbp = irq_state->rbp;
        for (int i = 0; i < 8 && rbp >= 0xFFFF800000000000ULL && (rbp & 7) == 0; i++) {
            uint64_t *frame = (uint64_t *)rbp;
            serial_puts(COM1, " 0x"); itoa_hex(frame[1], buf); serial_puts(COM1, buf);
            if (frame[0] <= rbp) break;
            rbp = frame[0];
        }
        serial_puts(COM1, "\n");
    }

    if (task_list) {
        task_t *t = task_list;
        int guard = 0;
        do {
            serial_puts(COM1, "  tid="); itoa(t->id, 10, buf); serial_puts(COM1, buf);
            serial_puts(COM1, " pid="); itoa(t->process ? (int64_t)t->process->pid : -1, 10, buf); serial_puts(COM1, buf);
            serial_puts(COM1, " "); serial_puts(COM1, task_state_str(t->state));
            if (t->process && t->process->exe_path[0]) {
                serial_puts(COM1, " "); serial_puts(COM1, t->process->exe_path);
            }
            if (t->rsp >= 0xFFFF800000000000ULL) {
                cpu_state_t *st = (cpu_state_t *)t->rsp;
                serial_puts(COM1, " cs=0x"); itoa_hex(st->cs, buf); serial_puts(COM1, buf);
                serial_puts(COM1, " rip=0x"); itoa_hex(st->rip, buf); serial_puts(COM1, buf);
            }
            if (t->futex_addr) {
                serial_puts(COM1, " futex=0x"); itoa_hex(t->futex_addr, buf); serial_puts(COM1, buf);
            }
            if (t->sigpending) {
                serial_puts(COM1, " sigpend=0x"); itoa_hex(t->sigpending, buf); serial_puts(COM1, buf);
            }
            if (t->sigmask) {
                serial_puts(COM1, " sigmask=0x"); itoa_hex(t->sigmask, buf); serial_puts(COM1, buf);
            }
            serial_puts(COM1, "\n");
            t = t->next;
            guard++;
        } while (t && t != task_list && guard < 64);
    }
    serial_puts(COM1, "=========================================================\n");
}

void lockdiag_spin_lock(lockdiag_spinlock_t *lock, const char *file, int line) {
    uint64_t spins = 0;
    while (__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED)) {
            __asm__ volatile("pause");
            spins++;
            if (spins == 50000000ULL) {
                char buf[32];
                serial_puts(COM1, "\n[LOCKDIAG] SPIN TIMEOUT on '");
                serial_puts(COM1, lock->name ? lock->name : "?");
                serial_puts(COM1, "' waiter_tid=");
                itoa(current_task ? (int64_t)current_task->id : -1, 10, buf);
                serial_puts(COM1, buf);
                serial_puts(COM1, " at "); serial_puts(COM1, file);
                serial_puts(COM1, ":"); itoa(line, 10, buf); serial_puts(COM1, buf);
                serial_puts(COM1, " | holder_tid="); itoa((int64_t)lock->owner_tid, 10, buf);
                serial_puts(COM1, buf);
                if (lock->owner_file) {
                    serial_puts(COM1, " at "); serial_puts(COM1, lock->owner_file);
                    serial_puts(COM1, ":"); itoa(lock->owner_line, 10, buf); serial_puts(COM1, buf);
                }
                serial_puts(COM1, "\n");
                lockdiag_dump_tasks("SPINLOCK DEADLOCK", NULL);
            }
        }
    }
    lock->owner_tid = current_task ? current_task->id : 0;
    lock->owner_file = file;
    lock->owner_line = line;
    lock->acquire_tick = tick;
}

void lockdiag_spin_unlock(lockdiag_spinlock_t *lock) {
    lock->owner_tid = 0;
    lock->owner_file = NULL;
    lock->owner_line = 0;
    __atomic_clear(&lock->locked, __ATOMIC_RELEASE);
}

void lockdiag_tick(cpu_state_t *state) {
    if (!state) return;

    if (state->cs == 0x08) {
        kernel_stall_ticks++;
        if (kernel_stall_ticks >= 500 && (tick - last_dump_tick) >= 500) {
            last_dump_tick = tick;
            lockdiag_dump_tasks("KERNEL STALL (>2s in Ring 0)", state);
        }
    } else {
        kernel_stall_ticks = 0;
        last_user_tick = tick;
    }

    if (last_switch_tick > 0 && (tick - last_switch_tick) >= 750 && (tick - last_dump_tick) >= 500) {
        last_dump_tick = tick;
        lockdiag_dump_tasks("SCHED STALL (>3s no task switch)", state);
    }

    // Periodic watchdog only if no syscall/progress happened for 10s
    if (last_user_tick > 0 && (tick - last_user_tick) >= 2500 && (tick - last_dump_tick) >= 2500) {
        bool has_cacao = false;
        if (task_list) {
            task_t *t = task_list;
            int g = 0;
            do {
                if (t->process && strstr(t->process->exe_path, "cacao")) {
                    has_cacao = true;
                    break;
                }
                t = t->next;
                g++;
            } while (t && t != task_list && g < 64);
        }
        if (has_cacao) {
            last_dump_tick = tick;
            lockdiag_dump_tasks("CACAO WATCHDOG (2s)", state);
        }
    }
}
