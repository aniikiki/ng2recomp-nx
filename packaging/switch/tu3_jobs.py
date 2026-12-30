"""Switch-only specializations for TU3 job counters and the ready word."""
import re


READY_SITES = {'822F3A98': ('r28', 1), '822F15F8': ('ctx.r8', 4),
               '8366C270': ('ctx.r10', 1), '83672EE8': ('ctx.r8', 1)}


def frame_publisher(source, address='822F3A98'):
    """Wake the render thread at the ready store, before unrelated work."""
    name = 'sub_' + address
    register, count = READY_SITES[address]
    body = source.read_text().split(f'DEFINE_REX_FUNC({name}) {{', 1)[1].split('\n}', 1)[0]
    store = f'REX_STORE_U32(r11.u32 + 13364, {register}.u32);'
    parts = body.split(store)
    if (len(parts) != count + 1 or f'// li {register.split(".")[-1]},1' not in parts[0] or
            any('r11.s64 = -2067464192;' not in before[-200:] for before in parts[:-1])):
        raise ValueError(f'unexpected ready word in TU3 {name}')
    # Keep the guest's complete control flow, including branches that never
    # publish. The same word can be written again after the next tick starts.
    calls = sorted(set(re.findall(r'\b(sub_[A-F0-9]+)\(ctx, base\);', body)))
    declarations = '\n'.join(f'DECLARE_REX_FUNC({call});' for call in calls)
    publish = f'''__atomic_store_n(reinterpret_cast<uint32_t*>(REX_RAW_ADDR(r11.u32 + 13364)),
                     __builtin_bswap32({register}.u32), __ATOMIC_RELEASE);
    Ng2NxNotifyFrameReady();'''
    entry = 'nx_' + name if address == '822F3A98' else name
    fallback = '' if entry != name else f'''
DECLARE_REX_FUNC({name});
'''
    guard = '' if entry != name else f'''
#ifdef NG2_NX_SMOKE
  if (!ng2::nx::NativeEnabled()) {{ __imp__{name}(ctx, base); return; }}
#endif'''
    return f'''
void Ng2NxNotifyFrameReady();
{declarations}{fallback}
REX_EXTERN({entry}) {{{guard}
{body.replace(store, publish)}
}}
'''


def job_counters(parts):
    # TU3 claims a slot, retires a job and registers a worker via three
    # lwarx/stwcx loops. mfmsr first takes the SDK recursive mutex just
    # to inspect its nesting count. Read the *previous* depth under the
    # immediately following acquisition. Keep the CAS, retry, MSR restore,
    # dispatch table, event wakeups and every guest-visible side effect.
    pch = (parts[0].parent / 'ng2_pch.h').read_text()
    for expected in ('auto lock_ = rex::thread::global_critical_region::AcquireDirect();',
                     'return ppc_global_lock_count_().load() ? 0 : 0x8000;',
                     'rex::thread::global_critical_region::mutex().lock();',
                     'ppc_global_lock_count_().fetch_add(1);'):
        if expected not in pch:
            raise ValueError('review SDK job lock semantics')
    for address, source in zip(('822F2750', '822F2870', '822F27B8'), parts, strict=True):
        name = 'sub_' + address
        body = source.read_text().split(f'DEFINE_REX_FUNC({name}) {{', 1)[1].split('\n}', 1)[0]
        reg = 'ctx.r9' if address == '822F2750' else 'ctx.r10'
        check = f'{reg}.u64 = REX_CHECK_GLOBAL_LOCK();'
        set_msr = 'ctx.msr = (ctx.r13.u32 & 0x8020) | (ctx.msr & ~0x8020);'
        original = f'{check}\n\t// mtmsrd r13,1\n\t{set_msr}\n\tREX_ENTER_GLOBAL_LOCK();'
        if (body.count(original) != 1 or body.count('REX_LEAVE_GLOBAL_LOCK();') != 1 or
                body.count('compare_exchange_strong(') != 1 or
                f'ctx.msr = ({reg}.u32 & 0x8020)' not in body):
            raise ValueError(f'changed guest lock sequence in {name}')
        combined = (f'REX_ENTER_GLOBAL_LOCK();\n\t{reg}.u64 = '
                    f'ppc_global_lock_count_().load() == 1 ? 0x8000 : 0;\n\t{set_msr}')
        calls = sorted(set(re.findall(r'\b(sub_[A-F0-9]+|__imp__\w+)\(ctx, base\);', body)))
        declarations = '\n'.join(f'DECLARE_REX_FUNC({call});' for call in calls)
        if address == '822F2870':
            post = 'sub_83833380(ctx, base);'
            if (body.count(post) != 1 or body.count('REX_CALL_INDIRECT_FUNC(ctr.u32);') != 1
                    or body.index(post) < body.index('compare_exchange_strong')):
                raise ValueError('unexpected TU3 job completion event')
            body = body.replace(post, 'if (ng2::nx::perfEnabled) ng2::nx::ObserveJobPost();\n\t' + post)
        yield f'''
DECLARE_REX_FUNC({name});
{declarations}
REX_EXTERN({name}) {{
#ifdef NG2_NX_SMOKE
  if (!ng2::nx::NativeEnabled()) {{ __imp__{name}(ctx, base); return; }}
#endif
{body.replace(original, combined)}
}}
'''
