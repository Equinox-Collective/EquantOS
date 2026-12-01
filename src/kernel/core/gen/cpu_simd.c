#include "cpu.h"
#include "../initcall.h"
#include "../../drivers/serial/serial.h"
#include "../../../libs/string.h"

bool g_xsave_enabled = false;
uint64_t g_xsave_mask = 0;
uint32_t g_xsave_size = 512;

static inline void cpuid_leaf(uint32_t leaf, uint32_t subleaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(subleaf));
}

static inline void xsetbv(uint32_t xcr, uint64_t val) {
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("xsetbv" :: "c"(xcr), "a"(lo), "d"(hi));
}

void fpu_enable_simd(void) {
    enable_fpu_sse();

    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpuid_leaf(1, 0, &a, &b, &c, &d);

    // Bit 26 = XSAVE, Bit 28 = AVX
    if ((c & (1u << 26)) && (c & (1u << 28))) {
        uint64_t cr4 = read_cr4();
        cr4 |= (1ULL << 18); // CR4.OSXSAVE
        write_cr4(cr4);

        cpuid_leaf(0x0D, 0, &a, &b, &c, &d);
        uint64_t xcr0 = 0x7ULL; // x87 (0) + SSE (1) + AVX (2)
        if ((a & 0xE0u) == 0xE0u) {
            xcr0 |= 0xE0ULL; // AVX-512: opmask (5) + ZMM_Hi256 (6) + Hi16_ZMM (7)
        }
        xsetbv(0, xcr0);

        cpuid_leaf(0x0D, 0, &a, &b, &c, &d);
        if (b <= 2752) {
            g_xsave_mask = xcr0;
            g_xsave_size = b;
            g_xsave_enabled = true;
        } else if (xcr0 & 0xE0ULL) {
            // Fallback to AVX without AVX-512 if size exceeds task buffer
            xcr0 = 0x7ULL;
            xsetbv(0, xcr0);
            cpuid_leaf(0x0D, 0, &a, &b, &c, &d);
            if (b <= 2752) {
                g_xsave_mask = xcr0;
                g_xsave_size = b;
                g_xsave_enabled = true;
            }
        }

        char buf[32];
        serial_puts(COM1, "[CPU] SIMD enabled: XCR0=0x");
        itoa_hex(g_xsave_mask, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, " xsave_size=");
        itoa(g_xsave_size, 10, buf);
        serial_puts(COM1, buf);
        serial_puts(COM1, "\n");
    } else {
        serial_puts(COM1, "[CPU] SIMD enabled: SSE only (no XSAVE/AVX)\n");
    }
}

static int __init simd_arch_initcall(void) {
    fpu_enable_simd();
    return 0;
}
arch_initcall(simd_arch_initcall);
