#!/usr/bin/env python3
"""Generate openal_table.c from static libopenal.a."""
import subprocess, sys

lib_a = sys.argv[1]
out_c = sys.argv[2]

syms = set()
out = subprocess.check_output(["nm", "-g", "--defined-only", lib_a], text=True)
for line in out.splitlines():
    parts = line.split()
    if len(parts) == 3 and parts[1] in ("T", "W"):
        s = parts[2]
        if s.startswith("al") or s.startswith("alc"):
            # Skip C++ mangled symbols
            if not s.startswith("_Z"):
                syms.add(s)

with open(out_c, "w") as f:
    f.write('#include <stddef.h>\n#include <string.h>\n\n')
    for s in sorted(syms):
        f.write(f'extern void {s}(void);\n')
    f.write('\ntypedef struct { const char *name; void *addr; } al_entry_t;\n')
    f.write('static const al_entry_t al_table[] = {\n')
    for s in sorted(syms):
        f.write(f'    {{ "{s}", (void *){s} }},\n')
    f.write('};\n\n')
    f.write('void *eq_openal_lookup(const char *name) {\n')
    f.write('    if (!name) return NULL;\n')
    f.write('    size_t lo = 0, hi = sizeof(al_table) / sizeof(al_table[0]);\n')
    f.write('    while (lo < hi) {\n')
    f.write('        size_t mid = lo + (hi - lo) / 2;\n')
    f.write('        int cmp = strcmp(name, al_table[mid].name);\n')
    f.write('        if (cmp == 0) return al_table[mid].addr;\n')
    f.write('        if (cmp < 0) hi = mid; else lo = mid + 1;\n')
    f.write('    }\n')
    f.write('    return NULL;\n')
    f.write('}\n')
