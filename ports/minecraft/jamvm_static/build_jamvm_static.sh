#!/bin/sh
# Links a static jamvm.elf with GNU Classpath's static JNI archives built in.
set -e

SYSROOT=/root/mc-build/sysroot
JAMVM_SRC=/root/mc-build/src/jamvm-2.0.0
WORK=/tmp/jamvm-static
rm -rf "$WORK" && mkdir -p "$WORK"

LIBS=""
for a in "$SYSROOT"/lib/classpath/*.a; do
    base=$(basename "$a" .a)
    short=${base#lib}
    dst="$WORK/${base}.a"
    cp "$a" "$dst"
    objcopy --redefine-sym "JNI_OnLoad=JNI_OnLoad_${short}" \
            --redefine-sym "JNI_OnUnload=JNI_OnUnload_${short}" "$dst"
    LIBS="$LIBS $dst"
done

python3 /repo/ports/minecraft/jamvm_static/gen_jni_table.py $LIBS "$WORK/static_jni_table.c"
gcc -O2 -fno-pie -fno-pic -c "$WORK/static_jni_table.c" -o "$WORK/static_jni_table.o"

# Link jamvm main + libjvm.a + static_jni_table.o + GNU Classpath JNI libs
gcc -O2 -fno-pie -fno-pic -static -no-pie \
    "$JAMVM_SRC/src/jam.o" \
    "$WORK/static_jni_table.o" \
    -Wl,--allow-multiple-definition \
    -Wl,--whole-archive $LIBS -Wl,--no-whole-archive \
    "$SYSROOT/lib/libjvm.a" \
    -lz -lffi -lm -lpthread -lrt \
    -o /repo/build/jamvm.elf

strip /repo/build/jamvm.elf
ls -lh /repo/build/jamvm.elf
