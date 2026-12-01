// src/kernel/core/mem/vmm.c - Advanced VMM with Canonical Paging and Safe Process Cloning
#include "vmm.h"
#include "string.h"
#include "pmm.h"
#include "../panic.h"
#include "stdio.h"
#include "../gen/cpu.h"
#include "../../drivers/serial/serial.h"
#include "../../proc/sched.h"
#include "../../proc/task.h"

void process_exit_current(int code); // proc/syscall.c
bool signal_deliver_trap(void *cpu_state_ptr, int signum, uint64_t fault_addr); // proc/syscall.c
// x86_64 page-table masks live in vmm.h (PTE_ADDR_MASK/PTE_FLAGS_MASK).
extern void term_print(const char *str);

static page_table_t *kernel_pml4;
uint64_t kernel_cr3;

static inline void invlpg(uint64_t virt) {
    __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

void pat_init(void) {
    // Configure IA32_PAT (0x277):
    // PA0: WB  (0x06) - Regular System RAM
    // PA1: WC  (0x01) - Write-Combining (VRAM Framebuffer via PTE_PWT)
    // PA2: UC- (0x07)
    // PA3: UC  (0x00) - Hardware PCI MMIO (PTE_PCD | PTE_PWT)
    // PA4: WB  (0x06)
    // PA5: WT  (0x04)
    // PA6: UC- (0x07)
    // PA7: UC  (0x00)
    uint64_t pat = read_msr(0x277);
    pat &= ~(0xFFULL << 8);
    pat |= (0x01ULL << 8); // Write-Combining strictly on PA1
    write_msr(0x277, pat);
}

static page_table_t *get_next_level(page_table_t *table, uint64_t index, bool allocate) {
    if (table[index] & PTE_PRESENT) {
        table[index] |= (PTE_PRESENT | PTE_USER | PTE_WRITABLE);
        uint64_t phys = table[index] & PTE_ADDR_MASK;
        return (page_table_t *)VIRT(phys);
    }

    if (!allocate) return NULL;

    void *next_level_phys = pmm_alloc();
    if (!next_level_phys) {
        PANIC("VMM: Out of physical memory for page tables!");
    }

    memset((void *)VIRT((uint64_t)next_level_phys), 0, PAGE_SIZE);
    table[index] = ((uint64_t)next_level_phys & PTE_ADDR_MASK) | PTE_PRESENT | PTE_WRITABLE | PTE_USER;

    return (page_table_t *)VIRT((uint64_t)next_level_phys);
}

// Map 2MB Huge Page directly into Page Directory (PDE)
void vmm_map_2mb(page_table_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags) {
    virt &= ~0x1FFFFFULL;
    phys &= ~0x1FFFFFULL;

    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    uint64_t pdpt_idx = (virt >> 30) & 0x1FF;
    uint64_t pd_idx   = (virt >> 21) & 0x1FF;

    page_table_t *pdpt = get_next_level(pml4, pml4_idx, true);
    page_table_t *pd   = get_next_level(pdpt, pdpt_idx, true);

    pd[pd_idx] = phys | (flags & PTE_FLAGS_MASK) | PTE_PRESENT | PTE_HUGE;
    invlpg(virt);
}

void vmm_map(page_table_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags) {
    virt &= ~0xFFFULL;
    phys &= PTE_ADDR_MASK;

    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    uint64_t pdpt_idx = (virt >> 30) & 0x1FF;
    uint64_t pd_idx   = (virt >> 21) & 0x1FF;
    uint64_t pt_idx   = (virt >> 12) & 0x1FF;

    page_table_t *pdpt = get_next_level(pml4, pml4_idx, true);
    page_table_t *pd   = get_next_level(pdpt, pdpt_idx, true);
    page_table_t *pt   = get_next_level(pd, pd_idx, true);

    pt[pt_idx] = phys | (flags & PTE_FLAGS_MASK) | PTE_PRESENT;
    invlpg(virt);
}

void vmm_unmap(page_table_t *pml4, uint64_t virt) {
    virt &= ~0xFFFULL;

    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    uint64_t pdpt_idx = (virt >> 30) & 0x1FF;
    uint64_t pd_idx   = (virt >> 21) & 0x1FF;
    uint64_t pt_idx   = (virt >> 12) & 0x1FF;

    if (!(pml4[pml4_idx] & PTE_PRESENT)) return;
    page_table_t *pdpt = (page_table_t *)VIRT(pml4[pml4_idx] & PTE_ADDR_MASK);

    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) return;
    page_table_t *pd = (page_table_t *)VIRT(pdpt[pdpt_idx] & PTE_ADDR_MASK);

    if (!(pd[pd_idx] & PTE_PRESENT)) return;
    page_table_t *pt = (page_table_t *)VIRT(pd[pd_idx] & PTE_ADDR_MASK);

    pt[pt_idx] = 0;
    invlpg(virt);
}

void vmm_init(void) {
    uint64_t cr3_val;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_val));
    kernel_cr3 = cr3_val & PTE_ADDR_MASK;
    kernel_pml4 = (page_table_t *)VIRT(kernel_cr3);

    pat_init();
    serial_puts(COM1, "[VMM] Page Table Subsystem & PAT initialized.\n");
}

page_table_t *vmm_create_address_space(void) {
    void *phys = pmm_alloc();
    if (!phys) return NULL;

    page_table_t *new_pml4 = (page_table_t *)VIRT((uint64_t)phys);
    memset(new_pml4, 0, PAGE_SIZE);

    // Share Higher-Half Kernel mappings (PML4 entries 256..511)
    for (int i = 256; i < 512; i++) {
        new_pml4[i] = kernel_pml4[i];
    }

    return new_pml4;
}

/* Deep Process Memory Cloning with Clean Address Sanitization */
page_table_t *vmm_clone_address_space(uint64_t parent_cr3_phys) {
    page_table_t *child = vmm_create_address_space();
    if (!child) return NULL;

    page_table_t *parent = (page_table_t *)VIRT(parent_cr3_phys & PTE_ADDR_MASK);

    // Clone user-space memory only (PML4 entries 0..255)
    for (int i = 0; i < 256; i++) {
        if (!(parent[i] & PTE_PRESENT)) continue;
        page_table_t *pdpt = (page_table_t *)VIRT(parent[i] & PTE_ADDR_MASK);

        for (int j = 0; j < 512; j++) {
            if (!(pdpt[j] & PTE_PRESENT)) continue;
            if (pdpt[j] & PTE_PAGE_SIZE) continue; // Skip huge pages

            page_table_t *pd = (page_table_t *)VIRT(pdpt[j] & PTE_ADDR_MASK);

            for (int k = 0; k < 512; k++) {
                if (!(pd[k] & PTE_PRESENT)) continue;
                if (pd[k] & PTE_PAGE_SIZE) continue; // Skip huge pages

                page_table_t *pt = (page_table_t *)VIRT(pd[k] & PTE_ADDR_MASK);

                for (int l = 0; l < 512; l++) {
                    if (!(pt[l] & PTE_PRESENT)) continue;

                    uint64_t virt = ((uint64_t)i << 39) | ((uint64_t)j << 30) |
                                    ((uint64_t)k << 21) | ((uint64_t)l << 12);

                    // Cleanly mask physical address and isolate flags
                    uint64_t parent_phys = pt[l] & PTE_ADDR_MASK;
                    uint64_t flags       = pt[l] & PTE_FLAGS_MASK;

                    void *child_phys = pmm_alloc();
                    if (!child_phys) {
                        vmm_destroy_address_space(PHYS(child));
                        return NULL;
                    }

                    // Safe copy using guaranteed canonical pointers
                    memcpy((void *)VIRT((uint64_t)child_phys), (void *)VIRT(parent_phys), PAGE_SIZE);

                    vmm_map(child, virt, (uint64_t)child_phys, flags);
                }
            }
        }
    }
    return child;
}

/* Page Fault Handler (#PF Interrupt Vector 14) */
void vmm_page_fault_handler(cpu_state_t *state) {
    uint64_t fault_addr;
    __asm__ volatile("mov %%cr2, %0" : "=r"(fault_addr));
     if (fault_addr < PAGE_SIZE) {
        bool from_user = (state->cs == 0x23) || ((state->error_code & 0x04) != 0);
        if (from_user && current_task && current_task->process) {
            if (signal_deliver_trap(state, 11 /* SIGSEGV */, fault_addr)) {
                return;
            }
            char buf[32];
            serial_puts(COM1, "\n[VMM FAULT] User NULL-page #PF (PID: ");
            itoa(current_task->process->pid, 10, buf);
            serial_puts(COM1, buf);
            serial_puts(COM1, ") CR2: 0x");
            itoa_hex(fault_addr, buf);
            serial_puts(COM1, buf);
            serial_puts(COM1, " | RIP: 0x");
            itoa_hex(state->rip, buf);
            serial_puts(COM1, buf);
            serial_puts(COM1, " | RSP: 0x");
            itoa_hex(state->user_rsp, buf);
            serial_puts(COM1, buf);
            serial_puts(COM1, " | ERR: 0x");
            itoa_hex(state->error_code, buf);
            serial_puts(COM1, buf);
            if (state->rip == 0 && state->user_rsp >= 0x1000 && state->user_rsp < 0x0000800000000000ULL) {
                uint64_t cr3_v;
                __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_v));
                if (vmm_get_phys((page_table_t *)VIRT(cr3_v & PTE_ADDR_MASK), state->user_rsp)) {
                    serial_puts(COM1, " | RET: 0x");
                    itoa_hex(*(uint64_t *)state->user_rsp, buf);
                    serial_puts(COM1, buf);
                }
            }
            serial_puts(COM1, "\n");
            process_exit_current(139); // 128 + SIGSEGV; closes descriptors, wakes parent
        }
        kernel_panic(state, __FILE__, __LINE__, "Fatal NULL pointer dereference (#PF)");
    }

    uint64_t cr3_val;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_val));
    page_table_t *pml4 = (page_table_t *)VIRT(cr3_val & PTE_ADDR_MASK);

    uint64_t pml4_idx = (fault_addr >> 39) & 0x1FF;
    uint64_t pdpt_idx = (fault_addr >> 30) & 0x1FF;
    uint64_t pd_idx   = (fault_addr >> 21) & 0x1FF;
    uint64_t pt_idx   = (fault_addr >> 12) & 0x1FF;

    // 1. Copy-On-Write (COW)
    if (pml4[pml4_idx] & PTE_PRESENT) {
        page_table_t *pdpt = (page_table_t *)VIRT(pml4[pml4_idx] & PTE_ADDR_MASK);
        if (pdpt[pdpt_idx] & PTE_PRESENT) {
            page_table_t *pd = (page_table_t *)VIRT(pdpt[pdpt_idx] & PTE_ADDR_MASK);
            if (pd[pd_idx] & PTE_PRESENT) {
                page_table_t *pt = (page_table_t *)VIRT(pd[pd_idx] & PTE_ADDR_MASK);
                uint64_t pte = pt[pt_idx];
                bool is_write_fault = (state->error_code & 0x02) != 0;

                if (is_write_fault && (pte & PTE_PRESENT) && (pte & PTE_COW)) {
                    uint64_t old_phys = pte & PTE_ADDR_MASK;
                    void *new_phys = pmm_alloc();
                    if (!new_phys) {
                        kernel_panic(state, __FILE__, __LINE__, "OOM during Copy-On-Write resolution!");
                    }

                    memcpy((void *)VIRT((uint64_t)new_phys), (void *)VIRT(old_phys), PAGE_SIZE);

                    uint64_t new_flags = (pte & PTE_FLAGS_MASK) & ~PTE_COW;
                    new_flags |= PTE_WRITABLE;

                    pt[pt_idx] = ((uint64_t)new_phys & PTE_ADDR_MASK) | new_flags;
                    invlpg(fault_addr);
                    return;
                }
            }
        }
    }

    // 2. User Stack Expansion
    if (fault_addr >= 0x7FE000000000ULL && fault_addr < 0x0000800000000000ULL) {
        void *new_stack_page = pmm_alloc();
        if (new_stack_page) {
            memset((void *)VIRT((uint64_t)new_stack_page), 0, PAGE_SIZE);
            vmm_map(pml4, fault_addr & ~0xFFFULL, (uint64_t)new_stack_page,
                    PTE_PRESENT | PTE_WRITABLE | PTE_USER);
            invlpg(fault_addr);
            return;
        }
    }

    bool from_user = (state->cs == 0x23) || ((state->error_code & 0x04) != 0);

    if (from_user) {
        if (signal_deliver_trap(state, 11 /* SIGSEGV */, fault_addr)) {
            return;
        }
        serial_puts(COM1, "\n[VMM FAULT] Segmentation Fault in User Process (PID: ");
        char buf[32];
        if (current_task && current_task->process) {
            itoa(current_task->process->pid, 10, buf);
            serial_puts(COM1, buf);
        }
        serial_puts(COM1, ") at CR2: 0x");
        itoa_hex(fault_addr, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, " | RIP: 0x");
        itoa_hex(state->rip, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, "\n");

        term_print("\n\033[31mSegmentation fault (core dumped)\033[0m\n");

        if (current_task && current_task->process) {
            process_exit_current(139); // 128 + SIGSEGV; closes descriptors, wakes parent
        }

        sched_yield();
        for (;;) { __asm__ volatile("hlt"); }
    }

    char buf[32];
    serial_puts(COM1, "\n[VMM KERNEL PANIC] Fatal Kernel Page Fault at CR2: 0x");
    itoa_hex(fault_addr, buf);
    serial_puts(COM1, buf);
    serial_puts(COM1, " | RIP: 0x");
    itoa_hex(state->rip, buf);
    serial_puts(COM1, buf);
    serial_puts(COM1, "\n");

    kernel_panic(state, __FILE__, __LINE__, "Fatal Kernel Page Fault (#PF)");
}

bool vmm_protect(page_table_t *pml4, uint64_t virt, bool user, bool writable) {
    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    uint64_t pdpt_idx = (virt >> 30) & 0x1FF;
    uint64_t pd_idx   = (virt >> 21) & 0x1FF;
    uint64_t pt_idx   = (virt >> 12) & 0x1FF;

    if (!(pml4[pml4_idx] & PTE_PRESENT)) return false;
    page_table_t *pdpt = (page_table_t *)VIRT(pml4[pml4_idx] & PTE_ADDR_MASK);
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) return false;
    page_table_t *pd = (page_table_t *)VIRT(pdpt[pdpt_idx] & PTE_ADDR_MASK);
    if (!(pd[pd_idx] & PTE_PRESENT) || (pd[pd_idx] & PTE_HUGE)) return false;
    page_table_t *pt = (page_table_t *)VIRT(pd[pd_idx] & PTE_ADDR_MASK);

    uint64_t pte = pt[pt_idx];
    if (!(pte & PTE_PRESENT)) return false;

    pte &= ~(PTE_USER | PTE_WRITABLE);
    if (user) pte |= PTE_USER;
    // A copy-on-write page stays read-only: the fault handler makes the private copy
    if (user && writable && !(pte & PTE_COW)) pte |= PTE_WRITABLE;
    pt[pt_idx] = pte;
    invlpg(virt);
    return true;
}

uint64_t vmm_get_phys(page_table_t *pml4, uint64_t virt) {
    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    uint64_t pdpt_idx = (virt >> 30) & 0x1FF;
    uint64_t pd_idx   = (virt >> 21) & 0x1FF;
    uint64_t pt_idx   = (virt >> 12) & 0x1FF;

    if (!(pml4[pml4_idx] & PTE_PRESENT)) return 0;
    page_table_t *pdpt = (page_table_t *)VIRT(pml4[pml4_idx] & PTE_ADDR_MASK);

    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) return 0;
    page_table_t *pd = (page_table_t *)VIRT(pdpt[pdpt_idx] & PTE_ADDR_MASK);

    if (!(pd[pd_idx] & PTE_PRESENT)) return 0;
    page_table_t *pt = (page_table_t *)VIRT(pd[pd_idx] & PTE_ADDR_MASK);

    if (!(pt[pt_idx] & PTE_PRESENT)) return 0;

    return (pt[pt_idx] & PTE_ADDR_MASK) + (virt & 0xFFF);
}

void vmm_destroy_address_space(uint64_t cr3_phys) {
    page_table_t *pml4 = (page_table_t *)VIRT(cr3_phys & PTE_ADDR_MASK);
    uint64_t max_ram_phys = pmm_get_total_memory();

    for (int i = 0; i < 256; i++) {
        if (pml4[i] & PTE_PRESENT) {
            page_table_t *pdpt = (page_table_t *)VIRT(pml4[i] & PTE_ADDR_MASK);
            for (int j = 0; j < 512; j++) {
                if ((pdpt[j] & PTE_PRESENT) && !(pdpt[j] & PTE_PAGE_SIZE)) {
                    page_table_t *pd = (page_table_t *)VIRT(pdpt[j] & PTE_ADDR_MASK);
                    for (int k = 0; k < 512; k++) {
                        if ((pd[k] & PTE_PRESENT) && !(pd[k] & PTE_PAGE_SIZE)) {
                            page_table_t *pt = (page_table_t *)VIRT(pd[k] & PTE_ADDR_MASK);
                            for (int l = 0; l < 512; l++) {
                                if (pt[l] & PTE_PRESENT) {
                                    uint64_t phys_page = pt[l] & PTE_ADDR_MASK;
                                    // КРИТИЧЕСКИЙ ФИКС: НЕ освобождаем MMIO (VRAM) и адреса за пределами RAM!
                                    if (!(pt[l] & PTE_PCD) && phys_page < max_ram_phys) {
                                        pmm_free((void *)phys_page);
                                    }
                                }
                            }
                            pmm_free((void *)(pd[k] & PTE_ADDR_MASK));
                        }
                    }
                    pmm_free((void *)(pdpt[j] & PTE_ADDR_MASK));
                }
            }
            pmm_free((void *)(pml4[i] & PTE_ADDR_MASK));
        }
    }
    pmm_free((void *)(cr3_phys & PTE_ADDR_MASK));
}