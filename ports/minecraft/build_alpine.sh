#!/bin/sh
# Alpine Linux (x86_64 static musl) build recipe for Minecraft 1.0.0 runtime deps:
#   - OSMesa (software OpenGL)
#   - OpenAL Soft (OSS /dev/dsp backend)
#   - GNU Classpath + JamVM (static interpreter JVM)
#
# Usage (inside Alpine x86_64 rootfs or chroot/bwrap):
#   sh ports/minecraft/build_alpine.sh [all|deps|osmesa|openal|classpath|jamvm]
set -e

STAGE=${1:-all}
PORT_DIR=$(cd "$(dirname "$0")" && pwd)
WORK=${WORK:-/root/mc-build}
PREFIX=$WORK/sysroot
SRC=$WORK/src
JOBS=$(nproc 2>/dev/null || echo 4)

MESA_VER=21.3.9
OPENAL_VER=1.23.1
CLASSPATH_VER=0.99
JAMVM_VER=2.0.0

mkdir -p "$SRC" "$PREFIX/lib/pkgconfig" "$PREFIX/bin" "$WORK/bin"

cat > "$WORK/bin/pkg-config" <<'EOF'
#!/bin/sh
exec /usr/bin/pkgconf --static "$@"
EOF
chmod 755 "$WORK/bin/pkg-config"
export PATH="$WORK/bin:$PATH"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig:/usr/lib/pkgconfig:/usr/share/pkgconfig"
export CFLAGS="-O2 -fno-pie -fno-pic"
export CXXFLAGS="-O2 -fno-pie -fno-pic"
export LDFLAGS="-L$PREFIX/lib -static -no-pie"

fetch() {
    f=$SRC/$(basename "$1")
    [ -f "$f" ] || wget -q -T 30 -t 5 -O "$f" "$1" || { rm -f "$f"; exit 1; }
    echo "$f"
}

stage_deps() {
    echo ">>> [deps] Installing Alpine static build dependencies..."
    apk add --no-progress -q build-base cmake meson ninja python3 py3-mako py3-setuptools bison flex \
        pkgconf wget tar xz bzip2 zlib-dev zlib-static libffi-dev \
        libx11-dev libx11-static libxext-dev libxext-static libxcb-dev libxcb-static \
        xorgproto linux-headers openjdk8
}

stage_osmesa() {
    [ -f "$PREFIX/.stamp-osmesa" ] && return 0
    echo ">>> [osmesa] Building Mesa $MESA_VER (gallium-osmesa / swrast)..."
    tb=$(fetch "https://archive.mesa3d.org/older-versions/21.x/mesa-${MESA_VER}.tar.xz")
    dir="$SRC/mesa-${MESA_VER}"
    rm -rf "$dir" && tar --no-same-owner -C "$SRC" -xf "$tb"
    sed -i 's/#ifdef __linux__/#ifdef __GLIBC__/g' "$dir/src/os/linux/x86_64/init.c"
    sed -i 's/shared_library(/library(/; /soversion :/d; /version : .8\.0\.0./d; /darwin_versions :/d' "$dir/src/gallium/targets/osmesa/meson.build"
    meson setup "$dir/build" "$dir" \
        --prefix="$PREFIX" \
        --default-library=static \
        -Dbuildtype=release \
        -Dplatforms=[] \
        -Dglx=disabled \
        -Degl=disabled \
        -Dgbm=disabled \
        -Dgallium-drivers=swrast \
        -Ddri-drivers=[] \
        -Dvulkan-drivers=[] \
        -Dosmesa=true \
        -Dllvm=disabled \
        -Dshared-glapi=disabled \
        -Dopengl=true \
        -Dgles1=disabled \
        -Dgles2=disabled \
        -Dzstd=disabled
    ninja -C "$dir/build" -j"$JOBS"
    ninja -C "$dir/build" install
    touch "$PREFIX/.stamp-osmesa"
}

stage_openal() {
    [ -f "$PREFIX/.stamp-openal" ] && return 0
    echo ">>> [openal] Building OpenAL Soft $OPENAL_VER (OSS /dev/dsp)..."
    tb=$(fetch "https://openal-soft.org/openal-releases/openal-soft-${OPENAL_VER}.tar.bz2")
    dir="$SRC/openal-soft-${OPENAL_VER}"
    rm -rf "$dir" && tar --no-same-owner -C "$SRC" -xf "$tb"
    sed -i 's/#ifdef __linux__/#ifdef __GLIBC__/g' "$dir/src/os/linux/x86_64/init.c"
    cmake -S "$dir" -B "$dir/build" -G Ninja \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DCMAKE_BUILD_TYPE=Release \
        -DLIBTYPE=STATIC \
        -DALSOFT_UTILS=OFF \
        -DALSOFT_EXAMPLES=OFF \
        -DALSOFT_TESTS=OFF \
        -DALSOFT_BACKEND_OSS=ON \
        -DALSOFT_BACKEND_ALSA=OFF \
        -DALSOFT_BACKEND_PULSEAUDIO=OFF \
        -DALSOFT_BACKEND_PIPEWIRE=OFF \
        -DALSOFT_BACKEND_JACK=OFF \
        -DALSOFT_BACKEND_SNDIO=OFF \
        -DALSOFT_BACKEND_PORTAUDIO=OFF \
        -DALSOFT_BACKEND_WAVE=OFF
    cmake --build "$dir/build" -j"$JOBS"
    cmake --install "$dir/build"
    touch "$PREFIX/.stamp-openal"
}

stage_classpath() {
    [ -f "$PREFIX/.stamp-classpath" ] && return 0
    echo ">>> [classpath] Building GNU Classpath $CLASSPATH_VER..."
    tb=$(fetch "https://ftp.gnu.org/gnu/classpath/classpath-${CLASSPATH_VER}.tar.gz")
    dir="$SRC/classpath-${CLASSPATH_VER}"
    rm -rf "$dir" && tar --no-same-owner -C "$SRC" -xf "$tb"
    sed -i 's/#ifdef __linux__/#ifdef __GLIBC__/g' "$dir/src/os/linux/x86_64/init.c"
    (cd "$dir" && ac_cv_func_epoll_create=no ./configure --prefix="$PREFIX" \
        --enable-static --disable-shared \
        --disable-gtk-peer --disable-gconf-peer --disable-plugin \
        --disable-alsa --disable-dssi --disable-gjdoc --disable-examples --disable-Werror)
    (cd "$dir" && make -j"$JOBS" && make install)
    touch "$PREFIX/.stamp-classpath"
}

stage_jamvm() {
    [ -f "$PREFIX/.stamp-jamvm" ] && return 0
    echo ">>> [jamvm] Building JamVM $JAMVM_VER..."
    tb=$(fetch "https://downloads.sourceforge.net/project/jamvm/jamvm/JamVM%20${JAMVM_VER}/jamvm-${JAMVM_VER}.tar.gz")
    dir="$SRC/jamvm-${JAMVM_VER}"
    rm -rf "$dir" && tar --no-same-owner -C "$SRC" -xf "$tb"
    sed -i 's/#ifdef __linux__/#ifdef __GLIBC__/g' "$dir/src/os/linux/x86_64/init.c"
    (cd "$dir" && ./configure --prefix="$PREFIX" \
        --enable-static --disable-shared \
        --with-classpath-install-dir="$PREFIX" \
        CFLAGS="$CFLAGS" LDFLAGS="$LDFLAGS")
    (cd "$dir" && make -j"$JOBS" && make install)
    touch "$PREFIX/.stamp-jamvm"
}

case "$STAGE" in
    deps)      stage_deps ;;
    osmesa)    stage_osmesa ;;
    openal)    stage_openal ;;
    classpath) stage_classpath ;;
    jamvm)     stage_jamvm ;;
    all)       stage_deps; stage_osmesa; stage_openal; stage_classpath; stage_jamvm ;;
    *)         echo "Unknown stage: $STAGE"; exit 1 ;;
esac
