#!/bin/sh
# Compiles LWJGL 2.9.3 native C sources + static GLX-over-OSMesa + OpenAL Soft
# into liblwjgl.a, then links the all-in-one static jamvm.elf.
set -e

SYSROOT=/root/mc-build/sysroot
LWJGL=/root/mc-build/src/lwjgl-lwjgl2.9.3
JAMVM_SRC=/root/mc-build/src/jamvm-2.0.0
WORK=/tmp/lwjgl-static
OBJ=$WORK/obj
rm -rf "$WORK" && mkdir -p "$OBJ"

export PATH=/root/mc-build/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export PKG_CONFIG_PATH="$SYSROOT/lib/pkgconfig:/usr/lib/pkgconfig:/usr/share/pkgconfig"

CFLAGS="-O3 -march=native -mtune=native -fno-pie -fno-pic -fgnu89-inline \
  -I$SYSROOT/include \
  -I/usr/lib/jvm/java-1.8-openjdk/include \
  -I/usr/lib/jvm/java-1.8-openjdk/include/linux \
  -I$LWJGL/src/native/common \
  -I$LWJGL/src/native/common/opengl \
  -I$LWJGL/src/native/linux \
  -I$LWJGL/src/native/linux/opengl \
  -I$LWJGL/src/native/generated/opengl \
  -I$LWJGL/src/native/generated/openal \
  -DLWJGL_LINUX -D_GNU_SOURCE"

echo ">>> [lwjgl] Generating OpenAL + OpenGL symbol tables..."
python3 /repo/ports/minecraft/lwjgl_static/gen_openal_table.py \
    "$SYSROOT/lib/libopenal.a" "$WORK/openal_table.c"
python3 /repo/ports/minecraft/lwjgl_static/gen_gl_table.py \
    "$SYSROOT/lib/libOSMesa.a" "$WORK/gl_table.c"

compile_c() {
    src=$1
    name=$(echo "$src" | sed 's|/|_|g; s|\.c$|.o|')
    gcc $CFLAGS -c "$src" -o "$OBJ/$name"
}

echo ">>> [lwjgl] Compiling bridge + LWJGL C sources..."
compile_c /repo/ports/minecraft/lwjgl_static/glx_osmesa.c
compile_c "$WORK/openal_table.c"
compile_c "$WORK/gl_table.c"

for f in \
    "$LWJGL"/src/native/common/*.c \
    "$LWJGL"/src/native/common/opengl/*.c \
    "$LWJGL"/src/native/linux/*.c \
    "$LWJGL"/src/native/linux/opengl/*.c \
    "$LWJGL"/src/native/generated/openal/*.c \
    "$LWJGL"/src/native/generated/opengl/*.c; do
    [ -f "$f" ] || continue
    case "$(basename "$f")" in
        extgl_glx.c|linux_al.c|linux_cl.c|extcl.c|*opencl*|*AWT*) continue ;;
    esac
    compile_c "$f"
done

echo ">>> [lwjgl] Archiving liblwjgl.a..."
ar rcs "$SYSROOT/lib/liblwjgl.a" "$OBJ"/*.o

echo ">>> [jamvm+lwjgl] Generating combined static JNI table..."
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
gcc -O2 -fno-pie -fno-pic -c "$WORK/static_jni_table.c" -o "$WORK/static_jni_table.o"

echo ">>> [jamvm+lwjgl] Linking static jamvm_mc.elf..."
OSMESA_LIBS=$(pkg-config --libs osmesa)
X11_LIBS=$(pkg-config --libs x11 xext xcb)

c++ -O2 -fno-pie -fno-pic -static -no-pie \
    -Wl,-u,pthread_mutexattr_init -Wl,-u,pthread_mutexattr_settype -Wl,-u,pthread_mutexattr_destroy \
    "$JAMVM_SRC/src/jam.o" \
    "$WORK/static_jni_table.o" \
    -Wl,--allow-multiple-definition \
    -Wl,--whole-archive $LIBS -Wl,--no-whole-archive \
    "$SYSROOT/lib/libjvm.a" \
    "$SYSROOT/lib/libopenal.a" \
    $OSMESA_LIBS \
    $X11_LIBS \
    -lstdc++ -lz -lffi -lm -lpthread -lrt \
    -o /repo/build/jamvm_mc.elf

strip /repo/build/jamvm_mc.elf
ls -lh /repo/build/jamvm_mc.elf
