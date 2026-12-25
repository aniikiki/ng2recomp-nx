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
        if len(pending) != 4:
            output.extend(line for line, _ in pending)
        else:
            groups += 1
            args = ', '.join(p for _, (dest, a, b) in pending for p in (a, b))
            output.append(f'\tng2::nx::MatrixRow({args},')
            output.append('\t    ' + ', '.join(d for _, (d, a, b) in pending) + ');')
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


def motion(address, source):
    name = f'sub_{address}'
    body = source.read_text().split(f'DEFINE_REX_FUNC({name}) {{', 1)[1].split('\n}', 1)[0]
    calls = sorted(set(re.findall(r'\b(sub_[A-F0-9]+)\(ctx, base\);', body)))
    declarations = '\n'.join(f'DECLARE_REX_FUNC({call});' for call in calls)
    return f'''
DECLARE_REX_FUNC({name});
{declarations}
REX_EXTERN(nx_{name}) {{
#ifdef __aarch64__
  if (ng2::nx::NativeEnabled()) {{
{lower(body, address)}
    return;
  }}
#endif
  __imp__{name}(ctx, base);
}}
'''
