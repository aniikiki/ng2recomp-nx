"""Lower independent TU3 matrix rows and animation blends in the local build.

Use generated expressions as the source of operand order, including VMX's
reversed lane numbering. Never move work across branches, calls, guest
memory accesses or floating-point mode changes.
"""
import re

REG = r'((?:ctx\.)?v\d+\.f32)'
LOAD = rf'simde_mm_load_ps\({REG}\)'
DOT = re.compile(rf'simde_mm_store_ps\({REG}, simde_mm_dp_ps\({LOAD}, {LOAD}, 0xFF\)\);')
BLEND = re.compile(rf'simde_mm_store_ps\({REG}, simde_mm_add_ps\(simde_mm_mul_ps\({LOAD}, {LOAD}\), {LOAD}\)\);')
PERMUTE = re.compile(r'simde_mm_shuffle_epi8\((simde_mm_load_si128\(\(simde__m128i\*\)(?:REX_RAW_ADDR\(ea\)|(?:ctx\.)?v\d+\.u8)\)), simde_mm_load_si128\(\(simde__m128i\*\)VectorMaskL\)\)')


def lower(body, address):
    output, pending = [], []
    groups = blends = 0

    def flush():
        nonlocal groups
        if len(pending) >= 2:
            groups += 1
            width = 4 if len(pending) == 4 else 2
            kernel = 'MatrixRow' if width == 4 else 'DotPair'
            batch = pending[:width]
            args = ', '.join(p for _, (dest, a, b) in batch for p in (a, b))
            output.append(f'\tng2::nx::{kernel}({args},')
            output.append('\t    ' + ', '.join(d for _, (d, a, b) in batch) + ');')
            del pending[:width]
        output.extend(line for line, _ in pending)
        pending.clear()

    for line in body.splitlines():
        if line.lstrip().startswith('//'):
            continue
        dot = DOT.fullmatch(line.strip())
        if dot:
            d, a, b = dot.groups()
            if any(dst in (a, b, d) for _, (dst, _, _) in pending):
                flush()
            pending.append((line, dot.groups()))
            if len(pending) == 4:
                flush()
            continue
        flush()
        blend = BLEND.fullmatch(line.strip())
        if blend:
            d, a, b, c = blend.groups()
            output.append(f'\tng2::nx::BlendVector({d}, {a}, {b}, {c});')
            blends += 1
        else:
            output.append(PERMUTE.sub(r'ng2::nx::ReverseVmx(\1)', line))
    flush()
    result = '\n'.join(output)
    if 'ReverseVmx(' not in result or not (groups or blends):
        raise ValueError(f'unexpected VMX code for {address}')
    return result


def motion(address, source, *, wrapped=True):
    name = f'sub_{address}'
    entry = f'nx_{name}' if wrapped else name
    body = source.read_text().split(f'DEFINE_REX_FUNC({name}) {{', 1)[1].split('\n}', 1)[0]
    calls = sorted(set(re.findall(r'\b(sub_[A-F0-9]+)\(ctx, base\);', body)))
    declarations = '\n'.join(f'DECLARE_REX_FUNC({call});' for call in calls)
    return f'''
DECLARE_REX_FUNC({name});
{declarations}
REX_EXTERN({entry}) {{
#ifdef __aarch64__
  if (ng2::nx::NativeEnabled()) {{
{lower(body, address)}
    return;
  }}
#endif
  __imp__{name}(ctx, base);
}}
'''


def visibility_slots(body, address):
    """Lower only TU3's private SP+80..143. Arrays start at SP+144."""
    from hashlib import sha256
    # Pin control flow and all indirect accesses as well as the addi/lvlx
    # pairs. A different title update requires a fresh stack layout audit.
    expected, count = {'837F11C8': ('d15c46cc1dbcda60', 43),
                       '837F1918': ('d9ad28b91ae3664c', 44)}[address]
    asm = '\n'.join(re.findall(r'// (.*)', body))
    if sha256(asm.encode()).hexdigest()[:16] != expected:
        raise ValueError(f'changed visibility stack layout in {address}')
    offsets = {}
    loads = []
    for op in asm.splitlines():
        add = re.fullmatch(r'addi (r\d+),r1,(\d+)', op)
        if add:
            offsets[add[1]] = int(add[2])
        elif op.startswith('lvlx '):
            loads.append(offsets[op.split(',')[-1]] - 80)
    if len(loads) != count or any(x & 3 or not 0 <= x < 64 for x in loads):
        raise ValueError(f'unexpected lvlx in {address}')
    stores = r'REX_STORE_U32\(ctx\.r1\.u32 \+ ([89]\d|1[0-3]\d|140), ([\w.]+)\);'
    body, n = re.subn(stores, lambda m: f'scratch.words[{(int(m[1])-80)//4}] = {m[2]};', body)
    if n != count + 6:
        raise ValueError(f'unexpected scratch store count in {address}')
    cursor = iter(loads)
    pattern = (r'simde_mm_store_si128\(\(simde__m128i\*\)((?:ctx\.)?v\d+\.u8), '
               r'simde_mm_shuffle_epi8\(simde_mm_load_si128\(\(simde__m128i\*\)REX_RAW_ADDR\(temp\.u32 & ~0xF\)\), '
               r'simde_mm_load_si128\(\(simde__m128i\*\)&VectorMaskL\[\(temp\.u32 & 0xF\) \* 16\]\)\)\);')
    body, n = re.subn(pattern, lambda m: f'scratch.LoadLeft<{next(cursor)}>({m[1]});', body)
    if n != count or 'VectorMaskL[' in body:
        raise ValueError(f'unexpected VMX load count in {address}')
    return body
