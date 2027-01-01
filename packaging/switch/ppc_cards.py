"""Make a Switch-only copy of a ReX partition with guest page write marks.

The SDK reserves the first MiB of its guest window for this purpose. The
ordinary desktop renderer and the generated input files stay untouched.
"""
from pathlib import Path
import re
import sys

# A generated store has a side-effect-free 32-bit address expression.
# Mark the starting page, including for stvx, dcbz and conditional stores.
# The consumer checks the preceding page too for unaligned stores and
# short, straight-line runs. Never coalesce atomic or MMIO stores.
STORE = re.compile(
    rb'(?:REX_(?:MM_)?STORE_U(?:8|16|32|64)\(([^,]+),|'
    rb'(?:simde_mm_store_si128\(\(simde__m128i\*\)|memset\(\(void\*\)|'
    rb'cr0.eq = reinterpret_cast<[^;]+?\()REX_RAW_ADDR\(([^)]+)\))')
STACK = re.compile(rb'ctx\.r1\.u32(?: \+ -?\d+)?')
FRAME = re.compile(rb'ea = -?\d+ \+ ctx\.r1\.u32;')
READ = (b'simde_mm_load_si128((simde__m128i*)REX_RAW_ADDR', b'reserved.u32 = *', b'reserved.u64 = *')


REG = rb'(?:ctx\.)?r[0-9]+'
WRITE_REG = re.compile(rb'(' + REG + rb')\.([su](?:8|16|32|64)) = ([^;]+);')
POINTER = re.compile(rb'(' + REG + rb')\.u32(?: \+ (-?[0-9]+))?')
IMM = re.compile(rb'-?[0-9]+')
SP = re.compile(rb'ctx\.r1\.[su](?:64|32)(?: \+ (-?[0-9]+))?')
VECTOR_EA = re.compile(rb'ea = \((' + REG + rb')\.u32(?: \+ (' + REG + rb')\.u32)?\) & ~0xF;')
LOCAL_SIMD = re.compile(rb'simde_mm_store_\w+\((?:\([^)]+\))?(?:ctx\.)?v[0-9]+\.\w+,')


def vector_address(code, known):
    m = VECTOR_EA.fullmatch(code)
    if not m:
        return None
    # Only a proven immediate may be added to a base. An index derived
    # from a load, even next to a spill, is not a known displacement.
    a, b = m.groups()
    value = known.get(b) if b else (None, 0)
    if b and (value is None or value[0] is not None):
        if a not in known or known[a][0] is not None:
            return None
        a, value = b, known[a]
    base, offset = known.get(a, (a, 0))
    if base is None:
        return None
    return base, offset + value[1]


def instrument(source):
    result = [b'#include "packaging/switch/guest_store.h"\n']
    previous = b''
    known, marks = {}, {}
    for line in source.splitlines(keepends=True):
        code = line.strip()
        prior, previous = previous, b''
        plain = line.startswith(b'\t') and line[1:2] not in (b' ', b'\t')
        if (b'++' in code or b'--' in code or b'REX_MM_' in code or
                (b'(' in code and not code.startswith((b'//', b'ea = (', b'REX_STORE_', b'simde_mm_store_'))
                 and b' = REX_LOAD_U' not in code)):
            plain = False
        if not plain:
            marks.clear()
            known.clear()
        if b'STORE_U' in code or b'REX_RAW_ADDR' in code:
            m = STORE.match(code)
            if m:
                addr = m[1] or m[2]
                if (b'++' in addr or b'--' in addr or
                    not re.fullmatch(rb'[a-zA-Z0-9_. +&~-]+', addr) or not code.endswith(b';')):
                    raise ValueError(code)
                stack = STACK.fullmatch(addr) or (addr == b'ea' and FRAME.fullmatch(prior))
                loc = None
                if plain and code.startswith(b'REX_STORE_'):
                    ptr = POINTER.fullmatch(addr)
                    if ptr:
                        base, off = known.get(ptr[1], (ptr[1], 0))
                        if base:
                            loc = base, off + int(ptr[2] or 0)
                elif plain and code.startswith(b'simde_mm_store_si128') and addr == b'ea':
                    loc = vector_address(prior, known)
                if loc and loc[0] == b'ctx.r1' and -32768 <= loc[1] < 32768:
                    stack = True
                if not stack:
                    if loc and loc[0] != b'ctx.r1' and -32768 <= loc[1] < 32768:
                        base, off = loc
                        low = high = off
                        if base in marks:
                            pos, original, first, last = marks[base]
                            if max(off, last) - min(off, first) <= 4096 - 32:
                                # A 16-byte alignment does not change the page.
                                # The lowest page covers this straight-line run
                                # because the reader checks the preceding page.
                                # Publish at the LAST store, before any exit.
                                result[pos] = original
                                low, high = min(off, first), max(off, last)
                                addr = base + b'.u32 + ' + str(low).encode()
                        marks[base] = len(result), line, low, high
                    else:
                        marks.clear()
                        known.clear()
                    line = b'\t{ ' + code + b' ng2::nx::MarkGuestStore(base, ' + addr + b'); }\n'
            elif not any(read in code for read in READ):
                raise ValueError(b'Unclassified guest access: ' + code)
            elif not LOCAL_SIMD.match(code):
                known.clear()
                marks.clear()
        elif not code or code.startswith(b'//'):
            pass
        elif code.startswith(b'ea = '):
            previous = code
        elif plain and (m := WRITE_REG.fullmatch(code)):
            reg, kind, expr = m.groups()
            marks.pop(reg, None)
            known.pop(reg, None)
            if reg == b'ctx.r1':
                marks.clear()
                known.clear()
            elif kind in (b'u64', b's64', b'u32', b's32'):
                if IMM.fullmatch(expr):
                    known[reg] = None, int(expr)
                elif sp := SP.fullmatch(expr):
                    known[reg] = b'ctx.r1', int(sp[1] or 0)
        elif not LOCAL_SIMD.match(code):
            # Includes labels, conditional paths, barriers and calls.
            known.clear()
            marks.clear()
        result.append(line)
    return b''.join(result)


if __name__ == '__main__':
    path, out = map(Path, sys.argv[1:])
    data = instrument(path.read_bytes())
    if not out.exists() or data != out.read_bytes():
        out.write_bytes(data)
