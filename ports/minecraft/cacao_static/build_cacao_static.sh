#!/bin/sh
# Links a static cacao_mc.elf with GNU Classpath + LWJGL + OSMesa + OpenAL.
set -e

SYSROOT=/root/mc-build/sysroot
CACAO_SRC=/root/mc-build/src/gnu_andrew-cacao-staging-900db2220376
WORK=/tmp/cacao-static
rm -rf "$WORK" && mkdir -p "$WORK"

export PATH=/root/mc-build/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export PKG_CONFIG_PATH="$SYSROOT/lib/pkgconfig:/usr/lib/pkgconfig:/usr/share/pkgconfig"

LIBS=""
for a in "$SYSROOT"/lib/classpath/*.a "$SYSROOT/lib/liblwjgl.a"; do
    base=$(basename "$a" .a)
    short=${base#lib}
    dst="$WORK/${base}.a"
    cp "$a" "$dst"
    objcopy --redefine-sym "JNI_OnLoad=JNI_OnLoad_${short}" \
            --redefine-sym "JNI_OnUnload=JNI_OnUnload_${short}" "$dst"
    LIBS="$LIBS $dst"
done

python3 /repo/ports/minecraft/jamvm_static/gen_jni_table.py $LIBS "$WORK/static_jni_table.c"
gcc -O3 -march=native -mtune=native -fno-pie -fno-pic -c "$WORK/static_jni_table.c" -o "$WORK/static_jni_table.o"
gcc -O3 -march=native -mtune=native -fno-pie -fno-pic -c /repo/ports/minecraft/cacao_static/cacao_dl_wrap.c -o "$WORK/cacao_dl_wrap.o"

OSMESA_LIBS=$(pkg-config --libs osmesa)
X11_LIBS=$(pkg-config --libs x11 xext xcb)

c++ -O3 -march=native -mtune=native -fno-pie -fno-pic -static -no-pie \
    -Wl,-u,pthread_mutexattr_init -Wl,-u,pthread_mutexattr_settype -Wl,-u,pthread_mutexattr_destroy \
    -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlclose -Wl,--wrap=dlerror \
    "$CACAO_SRC/src/cacao/cacao.o" \
    "$WORK/static_jni_table.o" \
    "$WORK/cacao_dl_wrap.o" \
    -Wl,--allow-multiple-definition \
    -Wl,--whole-archive $LIBS -Wl,--no-whole-archive \
    "$CACAO_SRC/src/cacao/.libs/libjvm.a" \
    "$SYSROOT/lib/libopenal.a" \
    $OSMESA_LIBS \
    $X11_LIBS \
    -lstdc++ -lz -lffi -lm -lpthread -lrt \
    -o /repo/build/cacao_mc.elf

cp /repo/build/cacao_mc.elf /repo/build/cacao_mc.sym
strip /repo/build/cacao_mc.elf
ls -lh /repo/build/cacao_mc.elf
