#!/usr/bin/env python3
"""Takes the ROM's own data out of the game's objects, for a .3dsx to share.

(From pmd-red-3ds's tool of the same name.) Every stretch of the objects'
data sections that is the ROM's own bytes (not counting the words the linker
fills in) is zeroed in a copy of the object, and listed in a table the game
reads at start to copy them back from the player's ROM (port/core/romdata.c).
The sections are then made zero-filled space (.bss.rom...), so they take no
room in the .3dsx: the few bytes in them that are neither the ROM's nor zero,
and the linker's pointers in them, go in small tables romdata.c puts back too.

sa3 has no map of where its matching build puts each object, so the stretches
are found by looking for them anywhere in the ROM, each one stretched as far
as the bytes agree. Where data is the ROM's bytes does not depend on them, so
the list made here, with the ROM, fits the objects built anywhere else from a
stand-in ROM of zeros, with the same compiler:

    rom_scrub.py --list list.txt ROM obj... [--strip DIR]   (here: make the list)
    rom_scrub.py --from-list list.txt[.xz] out_dir table.s obj... [--strip DIR]
                 [--objcopy arm-none-eabi-objcopy]          (anywhere)

Each list line: "<object> <section> <offset> <rom offset> <length>", the
object named by its path from DIR; and per section "= <object> <section>
<size> <sha1 of it with those zeroed>", checked when the list is used.
"""
import lzma
import os
import struct
import subprocess
import re
import sys

MIN_RUN = 8  # shorter matches are left (chance agreement; not worth a table entry)
KEY = 8      # bytes looked up in the ROM's index to start a stretch


# --- A small ELF reader/writer: sections and relocations ----------------------

class Elf:
    """ELF32 (the 3DS's objects) or ELF64 (the PC test runner's), little-endian."""
    def __init__(self, path):
        self.path = path
        self.data = bytearray(open(path, 'rb').read())
        d = self.data
        if d[:4] != b'\x7fELF' or d[4] not in (1, 2) or d[5] != 1:
            raise ValueError(path + ': not little-endian ELF')
        self.is64 = d[4] == 2
        if self.is64:
            self.shoff = struct.unpack_from('<Q', d, 0x28)[0]
            self.shentsize, self.shnum, self.shstrndx = struct.unpack_from('<HHH', d, 0x3A)
        else:
            self.shoff = struct.unpack_from('<I', d, 0x20)[0]
            self.shentsize, self.shnum, self.shstrndx = struct.unpack_from('<HHH', d, 0x2E)
        self.sections = []
        for i in range(self.shnum):
            o = self.shoff + i * self.shentsize
            if self.is64:
                name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from('<IIQQQQIIQQ', d, o)
            else:
                name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from('<10I', d, o)
            self.sections.append(dict(idx=i, name_off=name, type=typ, flags=flags, off=off, size=size,
                                      link=link, info=info, entsize=entsize))
        strtab = self.sections[self.shstrndx]
        for s in self.sections:
            n = s['name_off']
            end = d.index(b'\0', strtab['off'] + n)
            s['name'] = d[strtab['off'] + n:end].decode()

    def reloc_bytes(self, sec_idx):
        """The byte offsets in a section the linker writes (its relocations)."""
        cover = set()
        for s in self.sections:
            if s['type'] not in (9, 4) or s['info'] != sec_idx:  # SHT_REL, SHT_RELA
                continue
            if self.is64:  # (x86-64: 64-bit words for R_X86_64_64 / PC64, else 32)
                for k in range(s['size'] // 24):
                    r_off, r_info = struct.unpack_from('<QQ', self.data, s['off'] + k * 24)
                    width = 8 if (r_info & 0xFFFFFFFF) in (1, 24) else 4
                    cover.update(range(r_off, r_off + width))
                continue
            ent = 8 if s['type'] == 9 else 12
            for k in range(s['size'] // ent):
                r_off, r_info = struct.unpack_from('<II', self.data, s['off'] + k * ent)
                rtype = r_info & 0xFF
                width = 2 if rtype == 11 else 1 if rtype == 8 else 4  # (R_ARM_THM_CALL: two halfwords)
                cover.update(range(r_off, r_off + width))
        return cover

    def symbols(self):
        """ELF32: (name, value, binding, type, section index) by symbol index."""
        for t in self.sections:
            if t['type'] != 2:  # SHT_SYMTAB
                continue
            names = self.sections[t['link']]
            out = []
            for k in range(t['size'] // 16):
                nm, value, size, info, other, shndx = struct.unpack_from('<IIIBBH', self.data, t['off'] + k * 16)
                end = self.data.index(b'\0', names['off'] + nm)
                out.append((self.data[names['off'] + nm:end].decode(), value, info >> 4, info & 15, shndx))
            return out
        return []

    def abs32_relocs(self, sec_idx):
        """ELF32: a section's relocations as (offset, symbol index), if all
        are R_ARM_ABS32 on whole words in SHT_REL; else None."""
        if self.is64:
            return None
        out = []
        for s in self.sections:
            if s['info'] != sec_idx or s['type'] not in (9, 4):
                continue
            if s['type'] != 9:
                return None
            for k in range(s['size'] // 8):
                r_off, r_info = struct.unpack_from('<II', self.data, s['off'] + k * 8)
                if r_info & 0xFF != 2 or r_off % 4:
                    return None
                out.append((r_off, r_info >> 8))
        return out

    def save(self, path):
        open(path, 'wb').write(self.data)


class RomIndex:
    """Every place in the ROM, sorted by the 8 bytes there: finds where a
    piece of data is in the ROM at once."""
    def __init__(self, rom):
        import numpy as np
        self.np, self.rom = np, rom
        a = np.frombuffer(rom + bytes(8), dtype=np.uint8)
        keys = np.zeros(len(rom), dtype=np.uint64)
        for k in range(8):  # big-endian: sorted keys sort as the bytes do
            keys |= a[k:k + len(rom)].astype(np.uint64) << np.uint64(8 * (7 - k))
        self.order = np.argsort(keys, kind='stable')
        self.keys = keys[self.order]

    def places(self, piece8, limit=64):
        """Where these 8 bytes are (none if they are too common to say)."""
        np = self.np
        key = np.uint64(int.from_bytes(piece8, 'big'))
        lo = int(np.searchsorted(self.keys, key, 'left'))
        hi = int(np.searchsorted(self.keys, key, 'right'))
        if hi - lo > limit:
            return []
        return [int(x) for x in self.order[lo:hi]]


def match_section(data, relocs, rom, index):
    """(offset, ROM offset, length) of each stretch of data that is the ROM's."""
    import bisect
    n, out = len(data), []
    blocked = bytearray(n)
    for r in relocs:
        if r < n:
            blocked[r] = 1
    stops = sorted(r for r in relocs if r < n)

    def extend(i, at):
        """The end of the bytes from i that agree with the ROM's from at."""
        k = bisect.bisect_left(stops, i)
        limit = min(stops[k] if k < len(stops) else n, i + len(rom) - at)
        j = i
        step = 256
        while j < limit:  # (in big steps while they agree, then byte by byte)
            e = min(j + step, limit)
            if data[j:e] == rom[at + (j - i):at + (e - i)]:
                j = e
            elif step > 1:
                step //= 16 if step > 16 else step
            else:
                break
        return j

    delta = None  # ROM offset - section offset of the last stretch
    i = 0
    while i < n:
        if blocked[i]:
            i += 1
            continue
        best_end, best_at = i, -1
        # the last stretch's ROM bytes carried on (across a relocated word)
        if delta is not None and 0 <= i + delta < len(rom):
            j = extend(i, i + delta)
            if j - i >= 4:
                best_end, best_at = j, i + delta
        if best_at < 0 and i + KEY <= n and not any(blocked[i:i + KEY]):
            piece = bytes(data[i:i + KEY])
            if len(set(piece)) > 1:  # (all one byte: everywhere, and nobody's)
                for at in index.places(piece):
                    j = extend(i, at)
                    if j > best_end:
                        best_end, best_at = j, at
        if best_at >= 0 and best_end - i >= MIN_RUN:
            out.append((i, best_at, best_end - i))
            delta = best_at - i
            i = best_end
        elif best_at >= 0 and best_end - i >= 4 and delta == best_at - i:
            out.append((i, best_at, best_end - i))  # (a short piece between relocated words)
            i = best_end
        else:
            i += 1
    return out


# The port's own code (port/core, linked in as src/platform/n3ds): changes
# often, and none of its data is the ROM's, so the list leaves it alone.
SKIP = ('src/platform/n3ds/',)


def rest_hash(data, runs):
    """The section with its ROM stretches zeroed: the same here and in a
    build from a stand-in ROM, if the list fits that build."""
    import hashlib
    d = bytearray(data)
    for off, _, length in runs:
        d[off:off + length] = bytes(length)
    return hashlib.sha1(bytes(d)).hexdigest()


def run_sum(rom, at, length):
    """A run's check (romdata.c checks the sum of all of them): FNV-1a of its
    bytes, started from its ROM offset."""
    h = (2166136261 ^ at) & 0xFFFFFFFF
    for c in rom[at:at + length]:
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    return h


def scrub_section(elf, s, runs):
    for off, length in runs:
        elf.data[s['off'] + off:s['off'] + off + length] = bytes(length)


def write_table(path, entries, check, rest=(), ptrs=()):
    """The table for romdata.c. Per section (in the order of where they start
    in the ROM): its start, its number of runs (ULEB128), then each run as
    ULEB128 bytes from the last run's end, SLEB128 ROM offset from the last
    run's ROM end (the previous section's, for its first), ULEB128 length."""
    groups = {}
    for sym, off, rom_off, length in entries:
        groups.setdefault(sym, []).append((off, rom_off, length))
    order = sorted(groups, key=lambda g: min(r[1] for r in groups[g]))
    with open(path, 'w') as f:
        f.write('/* made by tools/rom_scrub.py: the ROM data to copy back at start */\n')
        f.write('.section .rodata.port_romdata,"a"\n.balign 4\n')
        f.write('.global gPortRomDataCount\ngPortRomDataCount:\n.4byte %d\n' % len(entries))
        f.write('.global gPortRomDataSum\ngPortRomDataSum:\n.4byte 0x%08x\n' % check)
        f.write('.global gPortRomDataGroups\ngPortRomDataGroups:\n.4byte %d\n' % len(order))
        f.write('.global gPortRomData\ngPortRomData:\n')
        rom_end = 0
        for sym in order:
            runs = sorted(groups[sym])
            f.write('.4byte %s\n.uleb128 %d\n' % (sym, len(runs)))
            end = 0
            vals = []
            for off, rom_off, length in runs:
                vals.append('.uleb128 %d\n.sleb128 %d\n.uleb128 %d\n' % (off - end, rom_off - rom_end, length))
                end, rom_end = off + length, rom_off + length
            f.write(''.join(vals))
            f.write('.balign 4\n')
        # the bytes of the zero-filled sections that are not the ROM's: per
        # section its start and (ULEB128) number of pieces, then each piece
        # as ULEB128 bytes on from the last one's end, ULEB128 length, bytes
        bysym = {}
        for sym, off, data in rest:
            bysym.setdefault(sym, []).append((off, data))
        f.write('.balign 4\n.global gPortRomRestGroups\ngPortRomRestGroups:\n.4byte %d\n' % len(bysym))
        f.write('.global gPortRomRest\ngPortRomRest:\n')
        for sym, pieces in bysym.items():
            f.write('.4byte %s\n.uleb128 %d\n' % (sym, len(pieces)))
            end = 0
            for off, data in sorted(pieces):
                f.write('.uleb128 %d\n.uleb128 %d\n.byte %s\n' % (off - end, len(data), ','.join(str(b) for b in data)))
                end = off + len(data)
            f.write('.balign 4\n')

        # the pointers in them: where, and what to
        f.write('.global gPortRomPtrCount\ngPortRomPtrCount:\n.4byte %d\n' % len(ptrs))
        f.write('.global gPortRomPtrs\ngPortRomPtrs:\n')
        for sym, off, target, addend in ptrs:
            f.write('.4byte %s+%d, %s%+d\n' % (sym, off, target, addend))

def main():
    args = sys.argv[1:]
    strip = None
    if '--strip' in args:
        i = args.index('--strip')
        strip = args[i + 1]
        del args[i:i + 2]

    def rel_name(p):
        return os.path.relpath(p, strip) if strip else p

    if args and args[0] == '--list':  # here, with the ROM: the offsets list
        list_path, rom_path, objs = args[1], args[2], args[3:]
        rom = open(rom_path, 'rb').read()
        index = RomIndex(rom)
        total = matched = check = 0
        with open(list_path, 'w') as f:
            f.write('# made by tools/rom_scrub.py --list: <object> <section> <offset> <ROM offset> <length>\n')
            for p in objs:
                rel = rel_name(p)
                if rel.startswith(SKIP):
                    continue
                elf = Elf(p)
                for s in elf.sections:
                    if s['type'] != 1 or not (s['flags'] & 2) or s['size'] == 0:  # PROGBITS, ALLOC
                        continue
                    if s['flags'] & 4:  # (code: compiled here, not the ROM's)
                        continue
                    total += s['size']
                    data = bytes(elf.data[s['off']:s['off'] + s['size']])
                    runs = match_section(data, elf.reloc_bytes(s['idx']), rom, index)
                    for off, rom_at, length in runs:
                        f.write('%s %s %d %d %d\n' % (rel, s['name'], off, rom_at, length))
                        matched += length
                        check = (check + run_sum(rom, rom_at, length)) & 0xFFFFFFFF
                    if runs:
                        f.write('= %s %s %d %s\n' % (rel, s['name'], s['size'], rest_hash(data, runs)))
            f.write('# sum 0x%08x\n' % check)
        print('rom_scrub: %d of %d data bytes are the ROM\'s' % (matched, total))
        return

    if args and args[0] == '--from-list':  # anywhere: zero the listed runs, and the table
        objcopy = 'arm-none-eabi-objcopy'
        if '--objcopy' in args:
            k = args.index('--objcopy')
            objcopy = args[k + 1]
            del args[k:k + 2]
        list_path, out_dir, table_path, objs = args[1], args[2], args[3], args[4:]
        listed, check, checks = {}, 0, {}
        opener = lzma.open if list_path.endswith('.xz') else open
        for line in opener(list_path, 'rt'):
            if line.startswith('# sum '):
                check = int(line.split()[2], 16)
            if line.startswith('#') or not line.strip():
                continue
            if line.startswith('= '):
                _, rel, sec, size, digest = line.split()
                checks[(rel, sec)] = (int(size), digest)
                continue
            rel, sec, off, rom_off, length = line.split()
            listed.setdefault(rel, []).append((sec, int(off), int(rom_off), int(length)))
        entries, rest, ptrs = [], [], []
        for n, p in enumerate(objs):
            rel = rel_name(p)
            out = os.path.join(out_dir, rel)
            os.makedirs(os.path.dirname(out), exist_ok=True)
            elf = Elf(p)
            by_sec = {}
            for sec, off, rom_off, length in listed.pop(rel, []):
                by_sec.setdefault(sec, []).append((off, rom_off, length))
            opts, moved, aliases = [], set(), {}
            syms = None
            for s in elf.sections:
                if s['name'] not in by_sec:
                    continue
                runs = by_sec[s['name']]
                for off, rom_off, length in runs:
                    if off + length > s['size']:
                        sys.exit('rom_scrub: %s %s: the list does not fit this object (not built the same way?)' % (rel, s['name']))
                want = checks.get((rel, s['name']))
                data = bytes(elf.data[s['off']:s['off'] + s['size']])
                if want is None or want != (s['size'], rest_hash(data, runs)):
                    sys.exit('rom_scrub: %s %s is not what the list was made from: the game changed, '
                             'or was built another way (remake it: make romdata-list)' % (rel, s['name']))
                scrub_section(elf, s, [(o, l) for o, _, l in runs])
                # a symbol at the section's start, for the table; and read-only
                # sections made writable (.data.rom...) or zero-filled (.bss.rom...), to be written at start
                sym = 'port_romdata_%d_%d' % (n, s['idx'])
                opts.append('--add-symbol=%s=%s:0,global' % (sym, s['name']))
                for off, rom_off, length in runs:
                    entries.append((sym, off, rom_off, length))
                # its pointers (the linker's words in it) moved to a table,
                # so it too can be left out of the .3dsx (see below)
                relocs = elf.abs32_relocs(s['idx'])
                if relocs:
                    if syms is None:
                        syms = elf.symbols()
                    for r_off, si in relocs:
                        name, value, bind, typ, shndx = syms[si]
                        if bind == 0 or not name:  # local: a global name for it
                            if shndx == 0 or shndx >= 0xFF00:
                                sys.exit('rom_scrub: %s: a pointer to an odd symbol' % rel)
                            name = aliases.get(si)
                            if name is None:
                                name = aliases[si] = 'port_romtgt_%d_%d' % (n, si)
                                opts.append('--add-symbol=%s=%s:%d,global' % (name, elf.sections[shndx]['name'], value))
                        at = s['off'] + r_off
                        addend = struct.unpack_from('<i', elf.data, at)[0]
                        elf.data[at:at + 4] = bytes(4)
                        ptrs.append((sym, r_off, name, addend))
                    opts.append('--remove-relocations=%s' % s['name'])
                    moved.add(s['name'])
            elf.save(out)
            if opts:
                subprocess.check_call([objcopy] + opts + [out])
                renames = []
                for s in elf.sections:
                    if s['name'] not in by_sec:
                        continue
                    if s['name'] in moved or not elf.reloc_bytes(s['idx']):
                        # nothing for the linker to write in it: no bytes in
                        # the .3dsx at all, only room (zeroed at load) for
                        # romdata.c to fill, and the few bytes that are not
                        # the ROM's and not zero kept in a table of their own
                        data = bytes(elf.data[s['off']:s['off'] + s['size']])
                        for m in re.finditer(rb'[^\0](?:\0{0,7}[^\0])*', data):
                            rest.append(('port_romdata_%d_%d' % (n, s['idx']), m.start(), m.group()))
                        renames.append('--rename-section=%s=.bss.rom%s,alloc' % (s['name'], s['name']))
                    elif not (s['flags'] & 1):
                        renames.append('--rename-section=%s=.data.rom%s,alloc,load,contents,data' % (s['name'], s['name']))
                if renames:
                    subprocess.check_call([objcopy] + renames + [out])
        if listed:
            sys.exit('rom_scrub: objects in the list not given: ' + ' '.join(sorted(listed)[:10]))
        write_table(table_path, entries, check, rest, ptrs)
        print('rom_scrub: %d objects, %d runs, %d bytes left to the ROM, %d bytes kept in %d pieces, %d pointers' %
              (len(objs), len(entries), sum(e[3] for e in entries), sum(len(r[2]) for r in rest), len(rest), len(ptrs)))
        return

    print(__doc__)
    sys.exit(1)


if __name__ == '__main__':
    main()
