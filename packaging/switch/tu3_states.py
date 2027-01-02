"""Keep TU3 state writes in order while specializing the common dispatch sites."""
from hashlib import sha256
import re


SETTERS = {
    48: '8375A998', 308: '8375B4D0', 60: '8375A298', 72: '8375A3B8',
    76: '8375A448', 80: '8375A328', 96: '8375A260', 56: '8375A200', 108: '8375AA00',
}
BINDERS = {
    '837670D8': '17a1f882749b1411',
    '837685B8': 'adf7709d8e9f4924',
    '83768668': 'f5ba0e5eed34a259',
    '837687A8': '77649bb586c8217d',
}
EXPECTED = {
    '837E4448': 'c251cafcecb178da',
    '837EC778': '169e68525dab1d26',
    '837EC688': '5fdfc9ce162e5917',
    '8375A998': '9a11d307138738b4',
    '8375B4D0': '766ef1f5b7649fea',
    '8375A298': 'd25dbafbecc1a442',
    '8375A3B8': '10ff86d471e76e6e',
    '8375A448': '90a218aaf3c8c050',
    '8375A328': '976a873d668d8e7e',
    '8375A260': '714cb2bf161d1c89',
    '8375A200': 'cd28160fac54ea8f',
    '8375AA00': '808a995cd37fa648',
    **BINDERS,
    '837EE640': '2033f1921b94405f',
}
INDIRECT = 'REX_CALL_INDIRECT_FUNC(ctr.u32);'


# All other guest registers are local in the source or remain in ctx.
REGISTERS = ('lr', *(f'r{i}' for i in range(3, 11)))
INLINE = 'static inline __attribute__((always_inline)) void'
PARAMS = 'PPCContext& ctx, StateBank& bank, uint8_t* base'
FALLBACK = 'bank.save(ctx); REX_CALL_INDIRECT_FUNC(ctr.u32); bank.load(ctx);'


def register_bank(name='StateBank', registers=REGISTERS):
    fields = '\n'.join(f'    decltype(PPCContext::{r}) {r};' for r in registers)
    load = '\n'.join(f'        {r} = c.{r};' for r in registers)
    save = '\n'.join(f'        c.{r} = {r};' for r in registers)
    return f'''struct {name} {{
{fields}
    void load(const PPCContext& c) {{
{load}
    }}
    void save(PPCContext& c) const {{
{save}
    }}
}};'''


def dispatch(offset, addr):
    # An offset alone does not imply a specific setter. Check the live
    # guest address and the original function pointer to respect hooks.
    return f'''
    if constexpr (Offset == {offset}) {{
        if (target == 0x{addr}u && bank.r3.u32 <= 0x9fffc000u &&
            REX_LOOKUP_FUNC(base, 0x{addr}u) == __imp__sub_{addr}) {{
#ifdef NG2_NX_SMOKE
            if (ng2::nx::CompareNative()) {{
                bank.save(ctx);
                VerifyStateSetter<{offset}>(ctx, base, __imp__sub_{addr},
                    [&](PPCContext& ctx, uint8_t* base) {{
                        state_{addr}(ctx, bank, base);
                        bank.save(ctx);
                    }});
                return;
            }}
#endif
            state_{addr}(ctx, bank, base);
            return;
        }}
    }}'''


def shader_binding(bodies):
    # The direct calls in this TU3 binder share a register file. Publish
    # the entire bank across ring refill, shader changes and error paths.
    # Keep the shader generation lock, reference writes and packets intact.
    external = ('sub_8375FB58', 'sub_83767B70', 'sub_83768448', '__imp__KeBugCheck')
    result = [f'REX_EXTERN({name});' for name in external]
    result.append(register_bank('BindingBank', ('r1', *REGISTERS)))
    params = PARAMS.replace('StateBank', 'BindingBank')
    for addr in BINDERS:
        body = re.sub(r'\bctx\.r1\b', 'bank.r1', bodies[addr])
        for name in external:
            call = f'{name}(ctx, base);'
            body = body.replace(call, f'bank.save(ctx); {call} bank.load(ctx);')
        for n in BINDERS:
            body = body.replace(f'sub_{n}(ctx, base);', f'bind_{n}(ctx, bank, base);')
        if 'REX_CALL' in body or body.count('(ctx, base);') != body.count('bank.load(ctx);'):
            raise ValueError(f'unexpected shader binder callback in {addr}')
        result.append(f'{INLINE} bind_{addr}({params}) {{\n{body}\n}}')
    result.append('''
REX_EXTERN(sub_837687A8) {
    if (!ng2::nx::NativeEnabled()) { __imp__sub_837687A8(ctx, base); return; }
    BindingBank bank;
    bank.load(ctx);
    bind_837687A8(ctx, bank, base);
    bank.save(ctx);
}''')
    return '\n'.join(result)


def light_flags(body):
    # The guest has already built two arrays of booleans on its stack.
    # Each loop updates a disjoint field in one device word. Keep both
    # dirty writes and the device pointer reload between the loops.
    for label, stop, dev, shift, count in (
            ('837EE790', '// li r10,1', 'r8', 5, 8),
            ('837EE7F8', '// ld r11,32(r6)', 'r6', 24, 4)):
        begin = body.index(f'loc_{label}:')
        end = body.index(stop, begin)
        # Keep the original read-modify-write order for an aliased stack
        # or physical mapping. The second loop leaves r7..r10 live.
        live = '' if shift == 5 else '''
            ctx.r7.u64 = 10112;
            ctx.r8.u64 = word;
            ctx.r9.s64 += 16;
            ctx.r10.u64 = 0;'''
        mask = ((1 << count) - 1) << shift
        body = body[:begin] + f'''
    {{
        const auto addr = ctx.{dev}.u32 + 10112u, flags = ctx.r9.u32;
        if (ctx.{dev}.u32 < 0x80000000u && flags < 0xA0000000u &&
            (addr + 4 <= flags || flags + {count * 4} <= addr)) {{
            uint32_t word = REX_LOAD_U32(addr) & ~{mask:#x}u;
            for (unsigned i = 0; i < {count}; ++i)
                word |= (REX_LOAD_U32(flags + i * 4) & 1u) << (i + {shift});
            REX_STORE_U32(addr, word);{live}
        }} else {{
{body[begin:end]}
        }}
    }}
    ''' + body[end:]
    return '''
REX_EXTERN(sub_837EE640) {
    if (!ng2::nx::NativeEnabled()) { __imp__sub_837EE640(ctx, base); return; }
''' + body + '\n}'


def state_chain(parts):
    bodies = {}
    for (address, digest), part in zip(EXPECTED.items(), parts, strict=True):
        body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{address}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 state function {address}')
        if address == '837EC688':
            # Both the empty and nonempty render-state paths join here.
            # The sampler loop calls an arbitrary hook on every iteration.
            # Leave it in the original context, including the final return.
            body, samplers = body.split('loc_837EC704:')
            if body.count(INDIRECT) != 1 or samplers.count(INDIRECT) != 1:
                raise ValueError('unexpected TU3 sampler dispatch')
        bodies[address] = (body if address == '837EE640' else
                           re.sub(r'\bctx\.(r[3-9]|r10|lr)\b', r'bank.\1', body))
    result = [f'DECLARE_REX_FUNC(sub_{n});' for n in (*EXPECTED, '837EF688')]
    result += ['#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)', register_bank()]
    for addr in SETTERS.values():
        leaf = bodies[addr]
        if 'REX_CALL' in leaf or 'ctx, base' in leaf or re.search(r'\bbank\.r3\.\w+\s*=', leaf):
            raise ValueError(f'not a state leaf {addr}')
        result.append(f'{INLINE} state_{addr}({PARAMS}) {{\n{leaf}\n}}')
    result.append(f'template<unsigned Offset> {INLINE} apply_state({PARAMS}, uint32_t target) {{')
    result.extend(dispatch(n, addr) for n, addr in SETTERS.items())
    result.append('    bank.save(ctx); REX_CALL_INDIRECT_FUNC(target); bank.load(ctx);\n}')
    block, restore = bodies['837E4448'], bodies['837EC688']
    setter = bodies['837EC778'].replace(INDIRECT, 'apply_state<Offset>(ctx, bank, base, ctr.u32);')
    result.append(f'template<unsigned Offset> {INLINE} set_state({PARAMS}) {{\n{setter}\n}}')
    # This caller selects immediate device offsets. Keep the store, dirty
    # queue and saved state logic of every call, including repeated values.
    chunks = block.split('sub_837EC778(ctx, base);')
    if len(chunks) != 16:
        raise ValueError('unexpected TU3 setter count')
    pieces = []
    for chunk in chunks[:-1]:
        offset, = re.findall(r'bank\.r4\.s64 = (\d+);', chunk)
        pieces.append(chunk + f'set_state<{offset}>(ctx, bank, base);')
    block = ''.join(pieces) + chunks[-1]
    block = block.replace('sub_837EF688(ctx, base);', 'bank.save(ctx); sub_837EF688(ctx, base); bank.load(ctx);')
    choices = '\n'.join(f'case {n}: apply_state<{n}>(ctx, bank, base, ctr.u32); break;' for n in SETTERS)
    restore = restore.replace(INDIRECT, f'''switch (bank.r10.u32) {{
{choices}
default: {FALLBACK} break;
}}''')
    restore += 'loc_837EC704:\n    bank.save(ctx);' + samplers
    # No bank reload after a sampler hook, and no stale bank write at exit.
    block = block.replace('return;', 'bank.save(ctx); return;')
    for addr, body in [('837E4448', block), ('837EC688', restore)]:
        if body.count('return;') != 1:
            raise ValueError('unexpected TU3 state exit')
        result.append(f'''
REX_EXTERN(sub_{addr}) {{
    if (!ng2::nx::NativeEnabled()) {{ __imp__sub_{addr}(ctx, base); return; }}
    StateBank bank;
    bank.load(ctx);
    {body}
}}''')
    result.append(shader_binding(bodies))
    result.append(light_flags(bodies['837EE640']))
    result.append('#endif')
    return '\n'.join(result)
