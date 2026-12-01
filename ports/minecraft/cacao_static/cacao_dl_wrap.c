#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>

void *nativeLibOpen(char *path);
void nativeLibClose(void *handle);
char *nativeLibError(void);
void *nativeLibSym(void *handle, char *symbol);

extern void VM_create(void);
extern void vm_run(void);

#define LIBJVM_HANDLE ((void *)(uintptr_t)0xCAFE0001)

int getcontext(ucontext_t *ucp) {
    if (!ucp) return -1;
    memset(ucp, 0, sizeof(*ucp));
    __asm__ volatile(
        "mov %%rbx, %0\n"
        "mov %%rbp, %1\n"
        "mov %%r12, %2\n"
        "mov %%r13, %3\n"
        "mov %%r14, %4\n"
        "mov %%r15, %5\n"
        "mov %%rsp, %6\n"
        : "=m"(ucp->uc_mcontext.gregs[REG_RBX]),
          "=m"(ucp->uc_mcontext.gregs[REG_RBP]),
          "=m"(ucp->uc_mcontext.gregs[REG_R12]),
          "=m"(ucp->uc_mcontext.gregs[REG_R13]),
          "=m"(ucp->uc_mcontext.gregs[REG_R14]),
          "=m"(ucp->uc_mcontext.gregs[REG_R15]),
          "=m"(ucp->uc_mcontext.gregs[REG_RSP])
    );
    ucp->uc_mcontext.gregs[REG_RIP] = (greg_t)__builtin_return_address(0);
    return 0;
}

void *__wrap_dlopen(const char *filename, int flag) {
    (void)flag;
    if (filename && strstr(filename, "libjvm")) {
        return LIBJVM_HANDLE;
    }
    return nativeLibOpen((char *)filename);
}

void *__wrap_dlsym(void *handle, const char *symbol) {
    if (handle == LIBJVM_HANDLE && symbol) {
        if (strcmp(symbol, "VM_create") == 0) return (void *)VM_create;
        if (strcmp(symbol, "vm_run") == 0) return (void *)vm_run;
        return NULL;
    }
    return nativeLibSym(handle, (char *)symbol);
}

int __wrap_dlclose(void *handle) {
    if (handle == LIBJVM_HANDLE) return 0;
    nativeLibClose(handle);
    return 0;
}

char *__wrap_dlerror(void) {
    return nativeLibError();
}
