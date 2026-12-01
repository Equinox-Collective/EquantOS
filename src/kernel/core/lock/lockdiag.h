#ifndef LOCKDIAG_H
#define LOCKDIAG_H

#include <stdint.h>
#include <stdbool.h>
#include "../panic.h"

typedef struct {
    volatile uint32_t locked;
    uint64_t owner_tid;
    const char *name;
    const char *owner_file;
    int owner_line;
    uint64_t acquire_tick;
} lockdiag_spinlock_t;

#define LOCKDIAG_SPINLOCK_INIT(n) { 0, 0, (n), NULL, 0, 0 }

void lockdiag_spin_lock(lockdiag_spinlock_t *lock, const char *file, int line);
void lockdiag_spin_unlock(lockdiag_spinlock_t *lock);

#define LOCKDIAG_LOCK(l)   lockdiag_spin_lock((l), __FILE__, __LINE__)
#define LOCKDIAG_UNLOCK(l) lockdiag_spin_unlock((l))

void lockdiag_on_switch(void);
void lockdiag_on_syscall(void);
void lockdiag_tick(cpu_state_t *state);
void lockdiag_dump_tasks(const char *reason, cpu_state_t *irq_state);

#endif // LOCKDIAG_H
