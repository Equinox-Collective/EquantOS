#!/usr/bin/env python3
"""Generate static_jni_table.c from static JNI archives for JamVM."""
import subprocess, sys, os

libs = sys.argv[1:-1]
out_c = sys.argv[-1]

java_syms = set()
onload_syms = {}

for lib in libs:
    base = os.path.basename(lib).replace(".a", "")
    # Strip leading 'lib'
    short = base[3:] if base.startswith("lib") else base
    out = subprocess.check_output(["nm", "-g", "--defined-only", lib], text=True)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in ("T", "W"):
            sym = parts[2]
            if sym.startswith("Java_"):
                java_syms.add(sym)
            elif sym == f"JNI_OnLoad_{short}":
                onload_syms[short] = sym

with open(out_c, "w") as f:
    f.write('#include <stddef.h>\n#include <stdint.h>\n#include <string.h>\n\n')
    for sym in sorted(java_syms):
        f.write(f'extern void {sym}(void);\n')
    for sym in sorted(onload_syms.values()):
        f.write(f'extern void {sym}(void);\n')

    f.write('\ntypedef struct { const char *name; void *addr; } jni_entry_t;\n')
    f.write('static const jni_entry_t jni_table[] = {\n')
    for sym in sorted(java_syms):
        f.write(f'    {{ "{sym}", (void *){sym} }},\n')
    f.write('};\n\n')

    f.write('void *nativeLibOpen(char *path) {\n')
    f.write('    if (!path) return NULL;\n')
    for idx, short in enumerate(sorted(onload_syms.keys()), start=2):
        f.write(f'    if (strstr(path, "{short}")) return (void *)(uintptr_t){idx};\n')
    for lib in libs:
        base = os.path.basename(lib).replace(".a", "")
        short = base[3:] if base.startswith("lib") else base
        if short not in onload_syms:
            f.write(f'    if (strstr(path, "{short}")) return (void *)1;\n')
    f.write('    if (strstr(path, "openal")) return (void *)1;\n')
    f.write('    return NULL;\n')
    f.write('}\n\n')

    f.write('void nativeLibClose(void *handle) { (void)handle; }\n')
    f.write('char *nativeLibError(void) { return "static-jni"; }\n')
    f.write('char *nativeLibPath(void) { return "/usr/lib/classpath"; }\n')
    f.write('char *nativeLibMapName(char *name) { return strdup(name); }\n\n')

    f.write('void *nativeLibSym(void *handle, char *symbol) {\n')
    f.write('    if (!symbol) return NULL;\n')
    f.write('    if (strcmp(symbol, "JNI_OnLoad") == 0) {\n')
    f.write('        uintptr_t h = (uintptr_t)handle;\n')
    for idx, short in enumerate(sorted(onload_syms.keys()), start=2):
        f.write(f'        if (h == {idx}) return (void *){onload_syms[short]};\n')
    f.write('        return NULL;\n')
    f.write('    }\n')
    f.write('    size_t lo = 0, hi = sizeof(jni_table) / sizeof(jni_table[0]);\n')
    f.write('    while (lo < hi) {\n')
    f.write('        size_t mid = lo + (hi - lo) / 2;\n')
    f.write('        int cmp = strcmp(symbol, jni_table[mid].name);\n')
    f.write('        if (cmp == 0) return jni_table[mid].addr;\n')
    f.write('        if (cmp < 0) hi = mid; else lo = mid + 1;\n')
    f.write('    }\n')
    f.write('    return NULL;\n')
    f.write('}\n')
