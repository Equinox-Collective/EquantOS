// src/kernel/core/panic.c - Production Full Register Dump
#include "panic.h"
#include "../drivers/serial/serial.h"
#include "../misc/power.h"
#include "gen/io.h"
#include "../../equterm/term.h"
#include "../../libs/string.h"
#include "../proc/sched.h"
#include <stdbool.h>

static bool in_panic = false;

static void poll_keyboard_enter_for_reboot(void) {
    while (1) {
        if (inb(0x64) & 0x01) {
            uint8_t scancode = inb(0x60);
            if (scancode == 0x1C) {
                break;
            }
        }
    }
}

void panic_handler(cpu_state_t *state) {
    // If exception came from Ring 3 (User Code CS == 0x23 or User Stack SS == 0x1B)
    if (state != NULL && (state->cs == 0x23 || state->ss == 0x1B || (state->error_code & 4) != 0)) {
        extern bool signal_deliver_trap(void *cpu_state_ptr, int signum, uint64_t fault_addr);
        int sig = 11; // SIGSEGV default
        if (state->int_no == 0) sig = 8;      // #DE -> SIGFPE
        else if (state->int_no == 6) sig = 4; // #UD -> SIGILL
        else if (state->int_no == 16 || state->int_no == 19) sig = 8; // #MF/#XM -> SIGFPE
        if (signal_deliver_trap(state, sig, 0)) {
            return;
        }
        extern task_t *current_task;
        char buf[32];
        serial_puts(COM1, "\n[USER EXCEPTION] vec=");
        itoa(state->int_no, 10, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, " err=0x");
        itoa_hex(state->error_code, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, " pid=");
        itoa((current_task && current_task->process) ? (int64_t)current_task->process->pid : -1, 10, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, " RIP=0x");
        itoa_hex(state->rip, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, " RSP=0x");
        itoa_hex(state->user_rsp, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, "\n");
        extern void term_print(const char *str);
        term_print("\n\033[31mSegmentation fault (core dumped)\033[0m\n");
        
        extern void sched_yield(void);
        if (current_task && current_task->process) {
            current_task->process->exit_code = 139; // 128 + SIGSEGV
            current_task->process->exited = true;
            current_task->state = TASK_STATE_ZOMBIE;
            current_task->running = false;
        }

        sched_yield();
        for (;;) { asm volatile ("hlt"); }
    }

    kernel_panic(state, NULL, 0, "Unhandled CPU Exception");
}

void __attribute__((noreturn)) kernel_panic(cpu_state_t *state, const char *file, int line, const char *message) {
    asm volatile ("cli");

    if (in_panic) {
        serial_puts(COM1, "\n[DOUBLE PANIC DETECTED] CPU Halted.\n");
        for (;;) { asm volatile ("hlt"); }
    }
    in_panic = true;

    char buf[32];
    uint64_t cr2_fault_addr = 0;
    if (state != NULL && state->int_no == 14) {
        term_print("CR2    : 0x"); itoa_hex(cr2_fault_addr, buf); term_print(buf); term_print("\n");
    }
    if (state != NULL && state->int_no == 13 && state->cs == 0x8) {
        uint64_t *frame = (uint64_t *)state->user_rsp;
        serial_puts(COM1, "\n[GP FRAME] RIP=0x"); itoa_hex(frame[0], buf); serial_puts(COM1, buf);
        serial_puts(COM1, " CS=0x"); itoa_hex(frame[1], buf); serial_puts(COM1, buf);
        serial_puts(COM1, " RFLAGS=0x"); itoa_hex(frame[2], buf); serial_puts(COM1, buf);
        serial_puts(COM1, " RSP=0x"); itoa_hex(frame[3], buf); serial_puts(COM1, buf);
        serial_puts(COM1, " SS=0x"); itoa_hex(frame[4], buf); serial_puts(COM1, buf);
        serial_puts(COM1, "\n");
    }

    // 1. ВЫВОД В SERIAL ПОРТ
    serial_puts(COM1, "\n\n==================================================\n");
    serial_puts(COM1, "                 [EQUANTOS PANIC]                 \n");
    serial_puts(COM1, "==================================================\n");

    if (message) {
        serial_puts(COM1, "Reason  : "); serial_puts(COM1, message); serial_puts(COM1, "\n");
    }
    if (file) {
        serial_puts(COM1, "File    : "); serial_puts(COM1, file);
        if (line > 0) {
            serial_puts(COM1, ":"); itoa(line, 10, buf); serial_puts(COM1, buf);
        }
        serial_puts(COM1, "\n");
    } else {
        (void)line;
    }

    if (state != NULL) {
        serial_puts(COM1, "\n--- CPU EXCEPTION / REGISTER DUMP ---\n");
        serial_puts(COM1, "Vector  : 0x"); itoa_hex(state->int_no, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | Error Code : 0x"); itoa_hex(state->error_code, buf); serial_puts(COM1, buf); serial_puts(COM1, "\n");

        serial_puts(COM1, "RIP     : 0x"); itoa_hex(state->rip, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | CS : 0x"); itoa_hex(state->cs, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | RFLAGS : 0x"); itoa_hex(state->rflags, buf); serial_puts(COM1, buf); serial_puts(COM1, "\n");

        serial_puts(COM1, "RSP     : 0x"); itoa_hex(state->user_rsp, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | SS : 0x"); itoa_hex(state->ss, buf); serial_puts(COM1, buf); serial_puts(COM1, "\n");

        serial_puts(COM1, "RAX     : 0x"); itoa_hex(state->rax, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | RBX : 0x"); itoa_hex(state->rbx, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | RCX : 0x"); itoa_hex(state->rcx, buf); serial_puts(COM1, buf); serial_puts(COM1, "\n");

        serial_puts(COM1, "RDX     : 0x"); itoa_hex(state->rdx, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | RSI : 0x"); itoa_hex(state->rsi, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | RDI : 0x"); itoa_hex(state->rdi, buf); serial_puts(COM1, buf); serial_puts(COM1, "\n");

        serial_puts(COM1, "RBP     : 0x"); itoa_hex(state->rbp, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | R8  : 0x"); itoa_hex(state->r8, buf); serial_puts(COM1, buf);
        serial_puts(COM1, " | R9  : 0x"); itoa_hex(state->r9, buf); serial_puts(COM1, buf); serial_puts(COM1, "\n");
    }
    serial_puts(COM1, "==================================================\n");

    // 2. ВЫВОД НА ЭКРАН ТЕРМИНАЛА
    term_clear();
    term_set_color(0x00FF0000);
    term_print("==================================================\n");
    term_print("                 [EQUANTOS PANIC]                 \n");
    term_print("==================================================\n\n");

    if (state != NULL) {
        term_print("Vector : 0x"); itoa_hex(state->int_no, buf); term_print(buf);
        term_print(" | Err : 0x"); itoa_hex(state->error_code, buf); term_print(buf); term_print("\n");

        term_print("RIP    : 0x"); itoa_hex(state->rip, buf); term_print(buf);
        term_print(" | CS  : 0x"); itoa_hex(state->cs, buf); term_print(buf); term_print("\n");

        term_print("RSP    : 0x"); itoa_hex(state->user_rsp, buf); term_print(buf);
        term_print(" | SS  : 0x"); itoa_hex(state->ss, buf); term_print(buf); term_print("\n");

        term_print("RAX    : 0x"); itoa_hex(state->rax, buf); term_print(buf);
        term_print(" | RBX : 0x"); itoa_hex(state->rbx, buf); term_print(buf); term_print("\n");
        term_print("RCX    : 0x"); itoa_hex(state->rcx, buf); term_print(buf);
        term_print(" | RDX : 0x"); itoa_hex(state->rdx, buf); term_print(buf); term_print("\n");
    }

    term_print("\nPress [ENTER] to reboot system.\n");
    poll_keyboard_enter_for_reboot();
    system_reboot();

    for (;;) { asm volatile ("cli; hlt"); }
}