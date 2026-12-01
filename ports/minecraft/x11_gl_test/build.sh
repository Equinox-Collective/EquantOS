#!/bin/sh
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
SYSROOT="$ROOT/sdk/sysroot"
GCC_INC=$(x86_64-elf-gcc -print-file-name=include)
LIBGCC=$(x86_64-elf-libgcc-file-name 2>/dev/null || x86_64-elf-gcc -print-libgcc-file-name)
OUT="$ROOT/build/x11_cube.elf"

x86_64-elf-gcc -O2 -nostdinc \
    -isystem "$SYSROOT/include" -isystem "$GCC_INC" \
    -fno-pie -fno-pic -D__linux__=1 \
    -c "$(dirname "$0")/x11_cube.c" -o "$ROOT/build/x11_cube.o"

x86_64-elf-gcc -static -nostdlib -no-pie \
    -Wl,-z,max-page-size=0x1000 -Wl,-z,noexecstack -Wl,-Ttext-segment=0x400000 \
    "$SYSROOT/lib/crt1.o" "$SYSROOT/lib/crti.o" "$ROOT/build/x11_cube.o" \
    -Wl,--start-group "$SYSROOT/lib/libc.a" "$LIBGCC" -Wl,--end-group \
    "$SYSROOT/lib/crtn.o" -o "$OUT"

echo "Built $OUT"
