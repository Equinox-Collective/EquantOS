# Minecraft 1.0.0 Port for EquantOS

This directory holds the build recipes and test harnesses for bringing up **Minecraft 1.0.0 (Java Edition)** on EquantOS.

## Architecture

Because EquantOS currently runs **static non-PIE x86_64 musl binaries** without `PT_INTERP`/`dlopen` or hardware 3D acceleration, the port targets:

1. **Software OpenGL:** Mesa `OSMesa` (`swrast` / `gallium-osmesa`) blitting into an X11 window on `Xfbdev.elf`.
2. **Audio:** `OpenAL Soft` built statically with the **OSS (`/dev/dsp`)** backend (Intel AC'97).
3. **JVM:** `JamVM 2.0.0` + `GNU Classpath 0.99` (interpreter-only, so it does not require `SIGSEGV` JIT traps), linked statically with JNI symbols built in.
4. **LWJGL 2.x:** LWJGL `2.9.3` native X11 + OSMesa + OpenAL bridge compiled into the static binary.

## Step-by-Step Bring-Up

1. **X11 + Software 3D Smoke Test** (no external deps, builds with `x86_64-elf-gcc` + `sdk/sysroot`):
   ```sh
   sh ports/minecraft/x11_gl_test/build.sh
   ```
   Produces `build/x11_cube.elf`.

2. **Full Static Stack (`OSMesa` + `OpenAL Soft` + `GNU Classpath` + `JamVM` + `LWJGL`)** inside Alpine x86_64:
   ```sh
   sh ports/minecraft/build_alpine.sh all
   ```
   Individual stages can also be run: `deps`, `osmesa`, `openal`, `classpath`, `jamvm`.
