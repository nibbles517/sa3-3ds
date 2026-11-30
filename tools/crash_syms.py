#!/usr/bin/env python3
"""Function names for the crash handler (port/3ds/main.c).

  crash_syms.py NM ELF > syms.s     the functions in ELF, as an assembly file
                                    (gPortSymCount/Addrs/Sizes/Names/Str)
  crash_syms.py NM ELF --check ELF2 warn if ELF2's functions moved

The .3dsx is linked twice: once without the table, then again with it. The
table only adds read-only data after all the code, so no function moves and
the names match the final program (--check makes sure).
"""
import subprocess
import sys


def functions(nm, elf):
    out = subprocess.run([nm, "-n", "-S", "--defined-only", elf], check=True,
                         capture_output=True, text=True).stdout
    funcs = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 4:
            addr, size, kind, name = parts
        elif len(parts) == 3:
            addr, kind, name = parts
            size = "0"
        else:
            continue
        if kind not in "TtWw" or name.startswith("$"):
            continue
        a = int(addr, 16)
        if a not in funcs or funcs[a][1] == 0:
            funcs[a] = (name, int(size, 16))
    return funcs


def main():
    nm, elf = sys.argv[1], sys.argv[2]
    funcs = functions(nm, elf)
    if len(sys.argv) > 4 and sys.argv[3] == "--check":
        after = functions(nm, sys.argv[4])
        moved = [n for a, (n, s) in funcs.items() if after.get(a, (None,))[0] != n]
        if moved:
            print("crash_syms: warning: %d functions moved (first: %s); crash reports' names may be off"
                  % (len(moved), moved[0]), file=sys.stderr)
        return
    addrs = sorted(funcs)
    blob = bytearray()
    offsets = []
    for a in addrs:
        offsets.append(len(blob))
        blob += funcs[a][0].encode("ascii", "replace")[:80] + b"\0"
    w = sys.stdout.write
    w('\t.section .rodata.portsyms,"a"\n\t.align 2\n')
    w("\t.global gPortSymCount\ngPortSymCount:\n\t.word %d\n" % len(addrs))
    for label, values in (("gPortSymAddrs", addrs), ("gPortSymSizes", [funcs[a][1] for a in addrs]),
                          ("gPortSymNames", offsets)):
        w("\t.global %s\n%s:\n" % (label, label))
        for i in range(0, len(values), 8):
            w("\t.word " + ",".join("0x%x" % v for v in values[i:i + 8]) + "\n")
    w("\t.global gPortSymStr\ngPortSymStr:\n")
    for i in range(0, len(blob), 64):
        w("\t.byte " + ",".join(str(b) for b in blob[i:i + 64]) + "\n")


if __name__ == "__main__":
    main()
