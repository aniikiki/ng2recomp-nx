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


# Only leaf routines with no guest calls or register aliases. A changed TU
# needs a fresh review of the register set and all exits before conversion.
LOCAL_MOTION = {
    '8233D3F8': '2950f2979f2f23e5',
    '82473628': '8dbb7e6ddca6aff2',
    '82857FE8': 'b0e70da0c18e3424',
    '837EDDE8': '0b830b5571477c02',
    '837EF210': '6ac7709fdf0cde03',
    '83810208': '3f058921316965f9',
}


# These TU3 leaves need only register promotion. Keep every original
# scalar and vector expression, including the order of guest accesses.
REGISTER_LEAVES = {
    '823393F0': '244ac3239726b205',
    '82471228': '8aa0818150cb2a72',
    '82473478': 'ca77ba407c7c3a53',
    '82484008': 'a031039a3e4466db',
    '8368E470': '22e28cd2f67dbdec',
    '82444148': '4305b4874182dae1',
    # Short, frequently executed TU3 leaves with fewer A57 memory
    # instructions and no additional guest store notifications.
    '8380EBB8': '42e0f49d4d164128',
    '823C1110': 'a13089da34240d08',
    '823BC100': 'd6ca26357f04f4c4',
    '823D5510': '891a2c413afa21bb',
    '8375BCF0': 'b39d75b16e8caa28',
    '823C0E68': 'c511e0ac609b393a',
    '823AFDC8': 'abd5bb16e894623a',
    '82450368': '574abe1cd75e0c21',
}


# TU3 routines with a single call and no branch across the call.
# Pin both the instruction sequence and the register publication point.
REGISTER_CALLS = {
    '8231F548': ('837F3B98', '6504e580c8c1eb10'),
    '837F3B98': ('83979B70', '33f522e70ba4bcd1'),
    '837F3E48': ('837EE640', 'f4b7940faa0cbe6d'),
    '8380D9E0': ('83810208', 'fcea1c6651ad06b7'),
}


def local_before_call(body, address):
    """Publish the guest registers on each exit and before invoking the child."""
    from hashlib import sha256
    child, expected = REGISTER_CALLS[address]
    call = f'sub_{child}(ctx, base);'
    if (sha256(body.encode()).hexdigest()[:16] != expected or body.count(call) != 1
            or re.findall(r'\b(?:sub_[0-9A-F]+|REX_CALL\w*)\s*\(', body) != [f'sub_{child}(']):
        raise ValueError(f'unexpected TU3 call in {address}')
    prefix, suffix = body.split(call)
    if 'goto ' in suffix or any(f'{label}:' not in prefix for label in re.findall(r'goto (loc_[0-9A-F]+)', prefix)):
        raise ValueError(f'unexpected TU3 control flow in {address}')
    reg = r'\bctx\.([rfv]\d+)\b'
    regs = sorted(set(re.findall(reg, prefix)))
    load = '\n'.join(f'auto loc{r} = ctx.{r};' for r in regs)
    save = '\n'.join(f'ctx.{r} = loc{r};' for r in regs)
    code = re.sub(reg, r'loc\1', prefix).replace('return;', '{ flush(); return; }')
    # The child can change all volatile registers. Keep the original
    # post-call reads from ctx, including any use of its return value.
    return (load + '\nauto flush = [&]{\n' + save + '\n};\n' + code
            + 'flush();\n' + call + suffix)


# TU3 routines with loops, branch targets or multiple child calls. Pin
# the full body, including the call targets, before moving any registers.
REGISTER_GROUPS = {
    '82323658': (10, '223758ff13305dde'),
    '82330B38': (3, '622cc9148923c5f6'),
    '823CD9C8': (3, '6cffbac09232231d'),
    '83755278': (1, 'd5fd89e484a73fc8'),
    '8375C908': (1, '8f71a3af39fbc9b6'),
    '82444308': (1, 'ac50cf96c17b64a1'),
}


def local_group(body, address):
    """Keep guest registers in locals between calls, including loop back edges."""
    from hashlib import sha256
    count, expected = REGISTER_GROUPS[address]
    call = r'\bsub_[0-9A-F]{8}\(ctx, base\);'
    if (sha256(body.encode()).hexdigest()[:16] != expected
            or len(re.findall(call, body)) != count
            or re.search(r'\bctx\b(?!\.)|\bREX_CALL\w*', re.sub(call, '', body))):
        raise ValueError(f'unexpected TU3 call group {address}')
    reg = r'\bctx\.([rfv]\d+)\b'
    regs = sorted(set(re.findall(reg, body)))
    init = '\n'.join(f'auto loc{r} = ctx.{r};' for r in regs)
    save = '\n'.join(f'ctx.{r} = loc{r};' for r in regs)
    load = '\n'.join(f'loc{r} = ctx.{r};' for r in regs)
    # Children can inspect or overwrite every register. Braces keep a
    # conditional call and both copies on exactly the same control path.
    inner = re.sub(reg, r'loc\1', body)
    inner = re.sub(call, r'{ publish(); \g<0> reload(); }', inner)
    return (init + '\nauto publish = [&]{\n' + save + '\n};\nauto reload = [&]{\n'
            + load + '\n};\n[&]{\n' + inner + '\n}();\npublish();\n')


def local_motion(body, address):
    """Keep guest register values live across guest loads and stores."""
    from hashlib import sha256
    expected = REGISTER_LEAVES[address] if address in REGISTER_LEAVES else LOCAL_MOTION[address]
    if (sha256(body.encode()).hexdigest()[:16] != expected
            or re.search(r'\b(?:sub_[0-9A-F]+|__imp__\w+|REX_CALL\w*)\s*\(', body)):
        raise ValueError(f'unexpected TU3 motion leaf {address}')
    code = body if address in REGISTER_LEAVES else lower(body, address)
    reg = r'\bctx\.([rvf]\d+)\b'
    regs = sorted(set(re.findall(reg, code)))
    load = '\n'.join(f'auto loc{r} = ctx.{r};' for r in regs)
    save = '\n'.join(f'ctx.{r} = loc{r};' for r in regs)
    # Leave FPSCR and every guest access in place. Return from the lambda
    # so early exits still publish the entire register set.
    inner = re.sub(reg, r'loc\1', code)
    return load + '\n[&]() {\n' + inner + '\n}();\n' + save


def matrix_transfers(body, address):
    """Lower TU3's matrix copies only where the destination is a private frame slot."""
    from hashlib import sha256
    # Pin the counter setup, all entries into the loops and uses of f0.
    digest, slots = {
        '837F22B8': ('7719ae072ff632c0', {
            '2388': 176, '23AC': 112, '2640': 112, '2704': 112, '27D8': 112,
            '2A10': 112, '2AC0': 112, '2AE4': 176, '2BF8': 112, '2C1C': 176, '2D10': 112}),
        '837F38D8': ('5c44da84f642cf27', {'3918': 128}),
    }[address]
    if sha256(body.encode()).hexdigest()[:16] != digest:
        raise ValueError(f'unexpected TU3 matrix transfers in {address}')
    code = lower(body, address)
    for suffix, offset in slots.items():
        label = 'loc_837F' + suffix
        start = code.index(label + ':\n')
        end = code.index(f'\tif (ctr.u32 != 0) goto {label};', start)
        copy = code[start+len(label)+2:end]
        dest = re.findall(r'REX_STORE_U64\((ctx\.r\d+)\.u32 \+ 0, ', copy)
        if len(dest) != 1 or code.count(label) != 2 or copy.count('--ctr.u64;') != 1:
            raise ValueError(label)
        # Preserve ordered loads/stores even when the source overlaps the
        # spill. Keep the original register increments and label barriers.
        copies = ''.join(copy.replace(dest[0] + '.u32 + 0', f'ctx.r1.u32 + {offset + i * 8}')
                         for i in range(8))
        code = code[:start] + copies + code[code.index(';', end)+1:]

    if address == '837F22B8':
        # Both vector blocks only copy four f32 words between mode switches.
        # f0 is local and dead after each copy. Finite f32, including every
        # subnormal, round-trips exactly through f64 in non-flushing mode.
        # Keep host NaN quieting and default-NaN behaviour on the cold path.
        pieces = code.split('ctx.fpscr.disableFlushModeUnconditional();')
        if len(pieces) != 3:
            raise ValueError(address)
        code = pieces[0]
        for part in pieces[1:]:
            copies, tail = part.split('ctx.fpscr.enableFlushMode();', 1)
            if copies.count('f0.f64') != 8:
                raise ValueError(address)
            copies = copies.replace('\n\ttemp.f32 = float(f0.f64);', '')
            copies = copies.replace('f0.f64 = double(temp.f32);', '''if ((temp.u32 & 0x7fffffffu) > 0x7f800000u) [[unlikely]] {
        ctx.fpscr.disableFlushMode();
        f0.f64 = double(temp.f32);
        temp.f32 = float(f0.f64);
    }''')
            code += copies + 'ctx.fpscr.enableFlushMode();' + tail
        return code

    return matrix_light_modes(code)


def matrix_light_modes(code):
    """Carry the last guest mode through the four light slots until the next call."""
    def change(old, new):
        nonlocal code
        if code.count(old) != 1:
            raise ValueError(old)
        code = code.replace(old, new)
    # f0 was narrowed with flush off just before the loop. Preserve that
    # exact result even if writes to a light alias the guest scratch slot.
    change('REX_STORE_U32(ctx.r1.u32 + 92, temp.u32);',
           'const uint32_t lightW = temp.u32;\n\tbool scalarExit = false;\n\t'
           'REX_STORE_U32(ctx.r1.u32 + 92, temp.u32);')
    change('ctx.fpscr.disableFlushModeUnconditional();\n\ttemp.f32 = float(f0.f64);',
           'temp.u32 = lightW;')
    # The only scalar in the loop is widened into f13 and saved to SP+108.
    # Keep both conversions together and use scalar mode for exceptional
    # inputs. The intervening instructions do not access temp or f13.
    change('ctx.fpscr.disableFlushMode();\n\ttemp.u32 = REX_LOAD_U32(ctx.r10.u32 + 12);\n\t'
           'ctx.f13.f64 = double(temp.f32);',
           '''temp.u32 = REX_LOAD_U32(ctx.r10.u32 + 12);
    if (uint32_t(((temp.u32 >> 23) & 255) - 1) >= 254 && (temp.u32 << 1)) [[unlikely]] {
        ctx.fpscr.disableFlushMode();
        // Keep the two FCVTs for signalling NaNs and FPCR.DN.
        volatile double widened = double(temp.f32);
        ctx.f13.f64 = widened;
        temp.f32 = float(ctx.f13.f64);
    } else {
        ctx.f13.f64 = double(temp.f32);
    }''')
    change('ctx.fpscr.disableFlushModeUnconditional();\n\ttemp.f32 = float(ctx.f13.f64);',
           'scalarExit = true;')
    # A slot may take neither branch. Flush mode must then carry through
    # from the last active slot. No callback occurs until the final setter.
    change('sub_837EE058(ctx, base);',
           'if (scalarExit) ctx.fpscr.disableFlushMode();\n\tsub_837EE058(ctx, base);')
    return re.sub(r'ctx\.fpscr\.enableFlushMode(?:Unconditional)?\(\);',
                  'scalarExit = false;\n\tctx.fpscr.enableFlushMode();', code)


def script_cursor(code):
    """Inline TU3's sole scope walk while preserving its register outputs."""
    # local_group pins the parent. The nested leaf is independently pinned
    # by local_motion and has no calls, flags or stores except cursor writes.
    start = 'loc_82444324:\n\tREX_LABEL_BARRIER();\n'
    stop = 'loc_82444408:\n'
    if code.count(start) != 1 or code.count(stop) != 1:
        raise ValueError('unexpected TU3 script cursor')
    a = code.index(start) + len(start)
    b = code.index(stop, a)
    # No external call remains. Keep the final publish and stack epilogue.
    prefix = code[:a].replace('auto reload =', '[[maybe_unused]] auto reload =')
    return prefix + '''    r11.u64 = REX_LOAD_U32(locr8.u32 + 20);
    for (;;) {
        const uint32_t op = REX_LOAD_U16(r11.u32);
        if (op < 0x4000u) {
            locr9.u64 = 0;
            locr10.u64 = (REX_LOAD_U16(r11.u32 + 2) + 1u) * 4u;
            r11.u64 = uint32_t(r11.u32 + locr10.u32);
        } else if (op & 0x8000u) {
            // Return with the previous r9/r10 for a top-level terminator.
            if (!locr6.u32 && op - 0x8006u <= 2u) goto loc_82444408;
            locr9.u64 = 1;
            locr10.u64 = op;
            if (op == 0x8006u) --locr6.u64;
            if (op == 0x8007u) locr7.u64 = 1;
            if (op == 0x8000u) {
                r11.u64 = 0;
                REX_STORE_U32(locr8.u32 + 20, r11.u32);
            }
            r11.u64 = uint32_t(r11.u32 + 4u);
        } else {
            if (!locr7.u32) ++locr6.u64;
            locr4.u64 = 0x800fu;
            locr7.u64 = 0;
            ctx.lr = 0x824443ecu;
            // sub_82444148 called with r4 == 0x800f. Its first record
            // necessarily has bit 14 set and bit 15 clear. A following
            // 0x8005 stops the lookahead, unlike a standalone 0x8005.
            uint32_t word = op;
            for (;;) {
                locr9.u64 = word >> 15;
                if (locr9.u32) {
                    locr10.u64 = word;
                    if (word != 0x8005u && word != 0x8009u && word != 0x800au) {
                        locr3.u64 = word == 0x800fu;
                        break;
                    }
                    r11.u64 = uint32_t(r11.u32 + 4u);
                } else {
                    locr10.u64 = word >> 14;
                    if (!locr10.u32) {
                        locr3.u64 = 0;
                        break;
                    }
                    r11.u64 = uint32_t(r11.u32 + (REX_LOAD_U16(r11.u32 + 2) + 1u) * 4u);
                }
                REX_STORE_U32(locr8.u32 + 20, r11.u32);
                word = REX_LOAD_U16(r11.u32);
                if (!locr9.u32 && ((word & 0x4000u) || word == 0x8005u)) {
                    locr3.u64 = 0;
                    break;
                }
            }
            continue;
        }
        REX_STORE_U32(locr8.u32 + 20, r11.u32);
    }
''' + code[b:]


def motion(address, source, *, wrapped=True):
    name = f'sub_{address}'
    entry = f'nx_{name}' if wrapped else name
    body = source.read_text().split(f'DEFINE_REX_FUNC({name}) {{', 1)[1].split('\n}', 1)[0]
    calls = sorted(set(re.findall(r'\b(sub_[A-F0-9]+)\(ctx, base\);', body)))
    declarations = '\n'.join(f'DECLARE_REX_FUNC({call});' for call in calls)
    direct = address in LOCAL_MOTION or address in REGISTER_LEAVES
    if address in REGISTER_GROUPS:
        code = local_group(body, address)
    elif address in REGISTER_CALLS:
        code = local_before_call(body, address)
    elif address in ('837F22B8', '837F38D8'):
        code = matrix_transfers(body, address)
    else:
        code = local_motion(body, address) if direct else lower(body, address)
    arch = '#ifdef __aarch64__'
    guard = 'ng2::nx::NativeEnabled()'
    if address == '82444308':
        # Only the current TU3 event record, owned by this interpreter.
        # No foreign pointer may use the fused cursor path.
        code = script_cursor(code)
        arch = '#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)'
        guard += ''' && uint32_t(ctx.lr) == 0x82443eacu &&
      ctx.r3.u32 >= 0x84168b00u && ctx.r3.u32 < 0x85028910u &&
      (ctx.r3.u32 - 0x84168b00u) % 0x20cu == 0 &&
      (ctx.r3.u32 - 0x84168b00u) / 0x20cu < REX_LOAD_U32(0x85028910u)'''
    return f'''
DECLARE_REX_FUNC({name});
{declarations}
REX_EXTERN({entry}) {{
{arch}
  if ({guard}) {{
{code}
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


# Only used on the two fingerprinted TU3 visibility bodies, after
# visibility_slots() has converted their private stack accesses.
_VEC = r'((?:ctx\.)?v\d+)\b'
_VECTOR_READ = re.compile(r'\b' + _VEC)
_MOVE = re.compile(rf'simde_mm_store_si128\(\(simde__m128i\*\){_VEC}\.u8, '
                   rf'simde_mm_load_si128\(\(simde__m128i\*\){_VEC}\.u8\)\);')
_INSERT = re.compile(rf'simde_mm_store_ps\({_VEC}\.f32, simde_mm_blend_ps\(simde_mm_load_ps\(\1\.f32\), '
                     rf'simde_mm_permute_ps\(simde_mm_load_ps\({_VEC}\.f32\), (\d+)\), (\d+)\)\);')
_SHUFFLE = re.compile(rf'simde_mm_store_si128\(\(simde__m128i\*\){_VEC}\.u32, '
                      rf'simde_mm_shuffle_epi32\(simde_mm_load_si128\(\(simde__m128i\*\){_VEC}\.u32\), '
                      r'(0x[0-9A-F]+)\)\);')
_STORE = re.compile(rf'simde_mm_store_(?:si128\(\(simde__m128i\*\)|ps\(){_VEC}\.(?:u8|u32|f32), ')
_LEFT = re.compile(rf'scratch\.LoadLeft<(\d+)>\({_VEC}\.u8\);')


def _source_lanes(control, mask):
    lanes = 0
    for i in range(4):
        if mask & (1 << i):
            lanes |= 1 << ((control >> (2*i)) & 3)
    return lanes


def narrow_left(body):
    """Walk backwards within straight-line code. An unknown use needs every lane."""
    live = {}

    def define(reg):
        mask = live.get(reg, 15)
        live[reg] = 0
        return mask

    def use(reg, mask):
        live[reg] = live.get(reg, 15) | mask

    lines = body.split('\n')
    for i in reversed(range(len(lines))):
        line = lines[i].strip()
        if op := _LEFT.fullmatch(line):
            offset, dst = op.groups()
            # lvlx puts the first big-endian word in host lane 3.
            # Only broadcast if all three other lanes are overwritten
            # before a read, branch, guest call or context save.
            if define(dst) == 8:
                word = int(offset) // 4
                lines[i] = f'\tvst1q_u32({dst}.u32, vdupq_n_u32(scratch.words[{word}]));'
        elif op := _INSERT.fullmatch(line):
            dst, src, control, mask = op.groups()
            needed = define(dst)
            use(dst, needed & ~int(mask))
            use(src, _source_lanes(int(control), needed & int(mask)))
        elif op := _SHUFFLE.fullmatch(line):
            dst, src, control = op.groups()
            use(src, _source_lanes(int(control, 16), define(dst)))
        elif op := _MOVE.fullmatch(line):
            dst, src = op.groups()
            use(src, define(dst))
        elif line.startswith(('if ', 'goto ', 'loc_', 'REX_LABEL', '#', '}', 'return', '{ save')) or 'ctx,' in line or 'save();' in line:
            live.clear()
        else:
            if op := _STORE.match(line):
                define(op[1])
                line = line[op.end():]
            for src in _VECTOR_READ.findall(line):
                use(src, 15)
    return '\n'.join(lines)


def _vector_shuffle(op):
    dst, src, bits = op.groups()
    control = int(bits, 16)
    x = f'vld1q_u32({src}.u32)'
    if control in (0x00, 0x55, 0xaa, 0xff):
        x = f'vdupq_laneq_u32({x}, {control & 3})'
    elif control in (0x4e, 0xb1, 0x1b):
        if control != 0x4e:
            x = f'vrev64q_u32({x})'
        if control != 0xb1:
            x = f'vextq_u32({x}, {x}, 2)'
    elif control == 0xe7:
        x = f'vcopyq_laneq_u32({x}, 0, {x}, 3)'
    else:
        return op[0]
    return f'vst1q_u32({dst}.u32, {x});'


def visibility_splats(body, address):
    """Fold the six splat comparisons in the audited sphere tests only."""
    # The dot result, radius, sign-flipped radius and zero are broadcasts.
    # A plane distance reloaded by the second loop was stored by the first
    # as a broadcast too. Keep every lane of the guest mask. Only CR6.LT
    # is read before the integer compare overwrites CR6.
    radius, zero, squared = {'837F11C8': (5, 12, 5), '837F1918': (6, 9, 7)}[address]
    for dst, a, b, op, reg in (
            (13, 0, radius, 'gt', 'ctx.r10'), (13, 0, 13, 'gt', 'ctx.r10'),
            (0, 0, zero, 'gt', 'ctx.r10'), (13, 0, zero, 'gt', 'r11'),
            (13, 13, zero, 'gt', 'ctx.r10'), (0, squared, 0, 'ge', 'r11')):
        old = (f'simde_mm_store_ps(ctx.v{dst}.f32, simde_mm_cmp{op}_ps('
               f'simde_mm_load_ps(ctx.v{a}.f32), simde_mm_load_ps(ctx.v{b}.f32)));\n'
               f'\tcr6.setFromMask(simde_mm_load_ps(ctx.v{dst}.f32), 0xF);\n'
               f'\t{reg}.u64 = (cr6.lt << 7) | (cr6.gt << 6) | (cr6.eq << 5) | (cr6.so << 4);\n'
               f'\t{reg}.u64 = __builtin_rotateleft64({reg}.u32 | ({reg}.u64 << 32), 0) & 0x80;')
        if body.count(old + f'\n\tcr6.compare<uint32_t>({reg}.u32, 0, xer);') != 1:
            raise ValueError(f'unexpected visibility comparison in {address}')
        cmp = '>' if op == 'gt' else '>='
        body = body.replace(old, f'vst1q_u32(ctx.v{dst}.u32, vdupq_n_u32('
                            f'ctx.v{a}.f32[0] {cmp} ctx.v{b}.f32[0] ? ~0u : 0u));\n'
                            f'\t{reg}.u64 = ctx.v{dst}.u32[0] & 0x80u;')
    return body


def visibility_vectors(body, address):
    """Preserve the eight ordered ld/std pairs, barriers and final counter."""
    tmp, dst, label = {'837F11C8': ('ctx.r9', 'ctx.r10', '837F1210'),
                       '837F1918': ('ctx.r8', 'ctx.r9', '837F1980')}[address]
    header = f'ctr.u64 = {tmp}.u64;\n'
    transfer = (f'\tREX_LABEL_BARRIER();\n\t{tmp}.u64 = REX_LOAD_U64(r11.u32 + 0);\n'
                f'\tr11.s64 = r11.s64 + 8;\n\tREX_STORE_U64({dst}.u32 + 0, {tmp}.u64);\n'
                f'\t{dst}.s64 = {dst}.s64 + 8;\n\t--ctr.u64;\n')
    loop = header + f'loc_{label}:\n' + transfer + f'\tif (ctr.u32 != 0) goto loc_{label};'
    if body.count(loop) != 1 or body.count('loc_' + label) != 2 or body.count(f'{tmp}.s64 = 8;') != 1:
        raise ValueError(f'unexpected visibility matrix loop in {address}')
    expected = {'837F11C8': (34, 9, 17), '837F1918': (37, 7, 18)}[address]
    body = narrow_left(body)
    counts = (body.count('vdupq_n_u32(scratch.words['), body.count('scratch.LoadLeft<'),
              len(_SHUFFLE.findall(body)))
    if counts != expected:
        raise ValueError(f'unexpected visibility lane dependencies in {address}: {counts}')
    body = _SHUFFLE.sub(_vector_shuffle, body)
    return body.replace(loop, header + '#pragma GCC unroll 8\n\tfor (unsigned i = 0; i < 8; ++i) {\n' +
                        transfer + '\t}')


def matrix_inputs(body, address):
    """Use TU3's private matrix and lane mask directly in the projection."""
    from hashlib import sha256
    label, digest, register, last = {
        '837F11C8': ('loc_837F15DC:', '376027255256d9be', 'ctx.r10', 9),
        '837F1918': ('loc_837F1C84:', '4b86ff6ee201ed2f', 'ctx.r9', 5),
    }[address]
    prefix, tail = body.split(label, 1)
    if sha256(''.join(prefix.split()).encode()).hexdigest()[:16] != digest:
        raise ValueError(f'review changed TU3 visibility input layout in {address}')

    # The mask at +144 and matrix at +160..223 are completely overwritten
    # by the center and planes before any branch out of this prefix.
    # All input ranges and TU3 constants have been checked for stack overlap.
    prefix, stores = re.subn(r'\tREX_STORE_U32\(ctx\.r1\.u32 \+ (?:144|148|152|156), ctx\.r[69]\.u32\);\n', '', prefix)
    if stores != 4:
        raise ValueError(f'unexpected visibility mask in {address}')
    begin = prefix.index('#pragma GCC unroll 8')
    end = prefix.index('\n\t}', begin) + 3
    prefix = prefix[:begin] + '''
    REX_LABEL_BARRIER();
    const auto* sourceMatrix = REX_RAW_ADDR(r11.u32);
    const auto row0 = vld1q_u8(sourceMatrix);
    const auto row1 = vld1q_u8(sourceMatrix + 16);
    const auto row2 = vld1q_u8(sourceMatrix + 32);
    const auto row3 = vld1q_u8(sourceMatrix + 48);
    ctr.u64 = 0;''' + prefix[end:]

    def replace(part, base, slot, expr):
        load = (f'ea = ({base}.u32) & ~0xF;\n\tsimde_mm_store_si128((simde__m128i*)ctx.v{slot}.u8, '
                'ng2::nx::ReverseVmx(simde_mm_load_si128((simde__m128i*)REX_RAW_ADDR(ea))));')
        if part.count(load) != 1:
            raise ValueError(f'unexpected visibility load v{slot} in {address}')
        return part.replace(load, expr)

    prefix = replace(prefix, 'r11', 0, 'vst1q_u32(ctx.v0.u32, (uint32x4_t{~0u, 0, 0, 0}));')
    for i, slot in enumerate((2, 3, 4, last)):
        base = register if address == '837F11C8' or i < 2 else 'r11'
        row = f'vrev64q_u8(row{i})'
        prefix = replace(prefix, base, slot, f'vst1q_u8(ctx.v{slot}.u8, vextq_u8({row}, {row}, 8));')
    return prefix + label + tail


def visibility_mode(body, address):
    # The audited TU3 paths use scalar FP registers solely to move float
    # words, widen them and toggle signs. All arithmetic uses VMX mode.
    # regularInputs and scalarInput cover each of the widened operands.
    # Both exits follow a vector test, including the early plane rejection.
    modes = re.findall(r'ctx\.fpscr\.(disable|enable)FlushMode(?:Unconditional)?\(\);', body)
    expected = {'837F11C8': (7, 12), '837F1918': (5, 10)}[address]
    if (modes.count('disable'), modes.count('enable')) != expected:
        raise ValueError(f'review TU3 visibility FP control {address}')
    body = re.sub(r'ctx\.fpscr\.disableFlushMode(?:Unconditional)?\(\);', '', body)
    return body.replace('ctx.fpscr.enableFlushModeUnconditional();', 'ctx.fpscr.enableFlushMode();')


def normalize_planes(body):
    """Normalize TU3's four side planes in parallel after the center transform."""
    from hashlib import sha256
    first = 'simde_mm_dp_ps(simde_mm_load_ps(ctx.v9.f32), simde_mm_load_ps(ctx.v9.f32), 0xEF)'
    start = body.rfind('\n', 0, body.index(first)) + 1
    end = body.index('loc_837F15DC:', start)
    block = ''.join(body[start:end].split())
    if sha256(block.encode()).hexdigest()[:16] != '328c5da7c91ae037':
        raise ValueError('review changed TU3 plane normalization')
    # VisibilityScratch::regularInputs has checked the view and its disjoint
    # stack range. Only the two remaining projection coefficients move up.
    # Keep the paired dp_ps(0xef) reductions, exact sqrt/div, then the same
    # separate multiply and add steps. The fourth plane can contain -0.
    return body[:start] + '''
    {
        const uint32_t view40 = REX_LOAD_U32(ctx.r4.u32 + 40);
        const uint32_t view44 = REX_LOAD_U32(ctx.r4.u32 + 44);
        temp.u32 = view40;
        ctx.f9.f64 = double(temp.f32);
        temp.u32 = view44;
        ctx.f8.f64 = double(temp.f32);
        const float edge = float(f0.f64);
        const float32x4_t x = vld1q_f32(ctx.v9.f32);
        const float32x4_t y = vld1q_f32(ctx.v8.f32);
        const float32x4_t z{edge, float(ctx.f9.f64), float(ctx.f13.f64), edge};
        const float32x4_t w{edge, -float(ctx.f8.f64), float(ctx.f12.f64), edge};
        const auto squares = [](float32x4_t v) {
            return vsetq_lane_f32(0.f, vmulq_f32(v, v), 0);
        };
        const auto xy = vpaddq_f32(squares(x), squares(y));
        const auto zw = vpaddq_f32(squares(z), squares(w));
        const auto len = vpaddq_f32(xy, zw);
        const auto inv = vdivq_f32(vdupq_n_f32(1.f), vsqrtq_f32(len));
        const auto half = vld1q_f32(ctx.v0.f32);
        const auto sqinv = vmulq_f32(inv, inv);
        const auto scaled = vmulq_f32(len, half);
        const auto err = vnegq_f32(vsubq_f32(vmulq_f32(scaled, sqinv), half));
        const auto scale = vaddq_f32(vmulq_f32(inv, err), inv);
        const auto zero = vceqzq_f32(len);
        auto* out = REX_RAW_ADDR(ctx.r1.u32 + 192);
        const auto saveRow = [&]<int I>(float32x4_t v) {
            const auto plane = vbslq_f32(vdupq_laneq_u32(zero, I), vdupq_laneq_f32(len, I),
                                         vmulq_laneq_f32(v, scale, I));
            const auto bytes = vrev64q_u8(vreinterpretq_u8_f32(plane));
            vst1q_u8(out + I * 16, vextq_u8(bytes, bytes, 8));
            return plane;
        };
        saveRow.template operator()<0>(x);
        saveRow.template operator()<1>(y);
        saveRow.template operator()<2>(z);
        vst1q_f32(ctx.v0.f32, saveRow.template operator()<3>(w));

        // Preserve the guest's live temporaries, including v29 and v30 on
        // an early rejection. Do not change any of the six plane decisions.
        vst1q_f32(ctx.v1.f32, w);
        vst1q_f32(ctx.v2.f32, vdupq_laneq_f32(sqinv, 2));
        vst1q_f32(ctx.v3.f32, vdupq_laneq_f32(sqinv, 3));
        vst1q_f32(ctx.v8.f32, vdupq_laneq_f32(scaled, 3));
        vst1q_f32(ctx.v9.f32, w);
        vst1q_f32(ctx.v10.f32, vdupq_laneq_f32(len, 3));
        vst1q_f32(ctx.v11.f32, vdupq_laneq_f32(inv, 3));
        vst1q_u32(ctx.v13.u32, vdupq_laneq_u32(zero, 3));
        vst1q_f32(ctx.v29.f32, (float32x4_t{0.f, 0.f, w[2], edge}));
        vst1q_u32(ctx.v30.u32, vdupq_laneq_u32(zero, 1));
        ctx.f12.u64 = ctx.f8.u64 ^ 0x8000000000000000ull;
        scratch.words[0] = view44 ^ 0x80000000u;
        temp.f32 = w[2];
        scratch.words[1] = temp.u32;
        temp.f32 = edge;
        scratch.words[2] = temp.u32;
        ctx.r7.s64 = ctx.r1.s64 + 80;
        ctx.r8.s64 = 1;
        ctx.r9.s64 = 1;
        ctx.r10.s64 = ctx.r1.s64 + 240;
        r11.u64 = ctx.r6.u64;
    }
''' + body[end:]


def ortho_planes(body):
    """Transform the center and assemble all six orthographic planes in TU3 order."""
    from hashlib import sha256
    first = 'simde_mm_store_si128((simde__m128i*)ctx.v12.u8, simde_mm_load_si128((simde__m128i*)ctx.v1.u8))'
    start = body.rfind('\n', 0, body.index(first)) + 1
    end = body.index('loc_837F1C84:', start)
    block = ''.join(body[start:end].split())
    if sha256(block.encode()).hexdigest()[:16] != '530167cee4b0f8a0':
        raise ValueError('review changed TU3 orthographic transform')
    return body[:start] + '''
    {
        // Both quaternion products reduce (0 + 1) + (2 + 3). Put each
        // reduction in its final lane, avoiding broadcasts and merges.
        const auto q = vld1q_f32(ctx.v0.f32);
        const auto x = vld1q_f32(ctx.v1.f32);
        const auto xr = vrev64q_f32(x);
        const auto qr = vrev64q_f32(q);
        const auto p = ng2::nx::DotRows(
            vmulq_f32(q, x), vmulq_f32(vld1q_f32(ctx.v4.f32), xr),
            vmulq_f32(vld1q_f32(ctx.v5.f32), vextq_f32(x, x, 2)),
            vmulq_f32(vld1q_f32(ctx.v13.f32), vextq_f32(xr, xr, 2)));
        const auto mul = [p](uint32x4_t sign, float32x4_t rhs) {
            const auto lhs = veorq_u32(vreinterpretq_u32_f32(p), sign);
            return vmulq_f32(vreinterpretq_f32_u32(lhs), rhs);
        };
        constexpr uint32_t s = 0x80000000u;
        const auto rotated = ng2::nx::DotRows(
            mul(uint32x4_t{0, s, s, s}, q), mul(uint32x4_t{0, 0, 0, s}, qr),
            mul(uint32x4_t{0, s, 0, 0}, vextq_f32(q, q, 2)),
            mul(uint32x4_t{0, 0, s, 0}, vextq_f32(qr, qr, 2)));
        const auto center = vsetq_lane_u32(ctx.v7.u32[0], vreinterpretq_u32_f32(rotated), 0);
        ctx.r10.s64 = -2113536000;
        ctx.fpscr.disableFlushModeUnconditional();
        ctx.f11.u64 = ctx.f6.u64 ^ 0x8000000000000000;
        temp.u32 = REX_LOAD_U32(ctx.r10.u32 + 30092);
        ctx.f10.f64 = double(temp.f32);
        const auto bits = [](double d) { return __builtin_bit_cast(uint32_t, float(d)); };
        const auto zero = scratch.words[7], pos = scratch.words[4], nearW = scratch.words[0];
        const auto neg = bits(ctx.f10.f64), farW = bits(ctx.f11.f64), leftW = bits(ctx.f12.f64);
        const auto store = [&](unsigned off, uint32x4_t row) {
            const auto bytes = vrev64q_u8(vreinterpretq_u8_u32(row));
            vst1q_u8(REX_RAW_ADDR(ctx.r1.u32 + off), vextq_u8(bytes, bytes, 8));
        };
        // VMX registers have W in lane zero. Keep the final view load
        // between the first and second plane stores, as in the guest.
        store(160, uint32x4_t{nearW, pos, zero, zero});
        temp.u32 = REX_LOAD_U32(r11.u32 + 36);
        ctx.f8.f64 = double(temp.f32);
        store(176, uint32x4_t{farW, neg, zero, zero});
        vst1q_u32(ctx.v5.u32, center);
        ctx.f11.u64 = ctx.f8.u64 ^ 0x8000000000000000;
        const auto topW = bits(ctx.f11.f64);
        store(144, center);
        const uint32x4_t y0{topW, zero, pos, zero}, y1{topW, zero, neg, zero};
        store(192, uint32x4_t{leftW, zero, zero, pos});
        store(208, uint32x4_t{leftW, zero, zero, neg});
        store(224, y0);
        store(240, y1);

        // Preserve every live VMX lane and the scratch bytes visible
        // after early returns. In particular v2 reads the old word at +88.
        vst1q_u32(ctx.v1.u32, y1);
        vst1q_u32(ctx.v2.u32, (uint32x4_t{zero, scratch.words[2], leftW, zero}));
        vst1q_u32(ctx.v3.u32, (uint32x4_t{0, 0, topW, zero}));
        vst1q_u32(ctx.v4.u32, y0);
        vst1q_u32(ctx.v8.u32, (uint32x4_t{0, 0, topW, zero}));
        vst1q_u32(ctx.v10.u32, (uint32x4_t{0, 0, zero, neg}));
        vst1q_u32(ctx.v12.u32, (uint32x4_t{0, 0, leftW, zero}));
        scratch.words[0] = pos;
        scratch.words[2] = topW;
        scratch.words[3] = zero;
        vst1q_u32(scratch.words + 4, (uint32x4_t{zero, zero, pos, zero}));
        vst1q_u32(scratch.words + 8, (uint32x4_t{leftW, neg, neg, zero}));
    }
    ctx.r3.s64 = ctx.r1.s64 + 80;
    ctx.r4.s64 = ctx.r1.s64 + 108;
    ctx.r5.s64 = ctx.r1.s64 + 88;
    ctx.r7.s64 = ctx.r1.s64 + 116;
    ctx.r8.s64 = 1;
    ctx.r9.s64 = 1;
    ctx.r10.s64 = ctx.r1.s64 + 240;
    r11.u64 = ctx.r6.u64;
''' + body[end:]
