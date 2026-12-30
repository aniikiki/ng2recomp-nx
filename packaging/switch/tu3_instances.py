"""Attach the ARM64 batch to the existing TU3 pose loop, after animation."""
from hashlib import sha256
import re


def point_stream(sources):
    """Classify point sprites once, retaining the original transform and output."""
    bodies = {}
    for (address, digest), path in zip({
        '82346E38': 'e13abfd0535b7cd2',  # loop, scale and stack layout
        '8233F768': '5f02b8a2b926205d',  # rotation
        '8233F5E0': '0b8d17212a03300c',  # sin/cos
        '837F11C8': '6f4fd16ed78c4a0c',  # plane setup and radius
        '837F1120': 'c302382ee89043d6',  # edge tests
    }.items(), sources, strict=True):
        body = path.read_text().split(f'DEFINE_REX_FUNC(sub_{address}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 point stream {address}')
        bodies[address] = body
    body = bodies['82346E38']
    names = sorted(set(re.findall(r'\b(sub_[A-F0-9]+)\(ctx, base\);', body)))
    decl = '\n'.join(f'DECLARE_REX_FUNC({n});' for n in ['sub_82346E38', *names])
    # The entry and exit of each active run retain the full TU3 sequence.
    # The next active record reinitializes the temporary registers. Only
    # the first branch uses the sphere test. Preserve the other loop and
    # the original 8234BF58 stream append, including its full-buffer exit.
    begin = 'if (cr6.eq) goto loc_82347348;'
    call = 'sub_837F11C8(ctx, base);'
    if body.count(begin) != 2 or body.count(call) != 1:
        raise ValueError('unexpected TU3 point loop')
    body = body.replace(begin, begin + '''
    path = Path::Original;
    if (r29.s32 + 1 < r28.s32 && !(r30.u32 & 15) &&
        r30.u32 <= 0xffffff00 && REX_LOAD_U32(r30.u32 + 112 + 80))
        path = points.classify(REX_RAW_ADDR(r30.u32));
    if (path == Path::Outside && !ng2::nx::CompareNative()) goto loc_82347348;''', 1)
    body = body.replace(call, '''
    if (path == Path::Inside && !ng2::nx::CompareNative() &&
        points.canAppend(REX_RAW_ADDR(r27.u32))) {
        ctx.r3.u64 = 1;
    } else {
        sub_837F11C8(ctx, base);
    }
    if (!observed) {
        observed = true;
        points.observe(REX_RAW_ADDR(ctx.r1.u32), ng2::nx::BigFloats(REX_RAW_ADDR(r31.u32 - 192))[3]);
    }
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative()) {
        static thread_local uint64_t rejects, accepts;
        if (path == Path::Outside)
            ng2::nx::Compared("point-stream", rejects, ctx.r3.u32 == 0);
        if (path == Path::Inside)
            ng2::nx::Compared("point-inside", accepts, ctx.r3.u32 == 1);
    }
#endif''')
    return f'''
{decl}
REX_EXTERN(sub_82346E38) {{
#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)
    if (!ng2::nx::NativeEnabled() || (ctx.r1.u32 & 15) || ctx.r1.u32 < 0x10800 ||
        ctx.r1.u32 >= 0xa0000000) {{
        __imp__sub_82346E38(ctx, base);
        return;
    }}
    ng2::nx::instances::PointBatch points;
    using Path = ng2::nx::instances::PointBatch::Path;
    Path path = Path::Original;
    bool observed = false;
{body}
#else
    __imp__sub_82346E38(ctx, base);
#endif
}}
'''


def lower_instances(code, sources):
    # Pin the loop, its stack layout, the view scratch and the stream sink.
    # Keep the original body in place for edges, unusual inputs and verification.
    fingerprints = {
        '8235E1A0': '5e5f3e3b10b5a4d6',
        '82342F30': '2a808330b9d6f023',
        '8234BF58': '4e5e139f272c2f6d',
        '8235D210': 'a444c0a14050ccba',
        '8233F768': '994c3e1dd09b2283',
        '8233F5E0': 'b69ee8965df2cec1',
        '837F11C8': 'a24abc70cd00aa6d',
    }
    for (fn, expected), path in zip(fingerprints.items(), sources, strict=True):
        body = path.read_text().split(f'DEFINE_REX_FUNC(sub_{fn}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(body.encode()).hexdigest()[:16] != expected:
            raise ValueError(f'review changed TU3 instance ABI in {fn}')
    for anchor, replacement in (
        ('REX_FUNC_PROLOGUE();', """REX_FUNC_PROLOGUE();
    ng2::nx::instances::Batch batch;
    int64_t batchStart = 0;
    uint32_t placements = 0;"""),
        ('loc_8235E59C:\n\tREX_LABEL_BARRIER();', """if (ng2::nx::perfEnabled) {
        placements = ctx.r9.u32;
        batchStart = ng2::nx::StartPlacementBatch();
    }
loc_8235E59C:
    REX_LABEL_BARRIER();
    if (r27.u32 == 1) batch.begin(base, r31.u32, ctx.r1.u32, r26.u32);"""),
        ('loc_8235E758:', """loc_8235E758:
    if (batchStart) ng2::nx::FinishPlacementBatch(batchStart, placements);"""),
        ('ctx.lr = 0x8235E5AC;\n\tsub_8235D210(ctx, base);', '''ctx.lr = 0x8235E5AC;
    if (batch.placement(base, r27.u32, ctx.r1.u32, [&] { sub_8235D210(ctx, base); }))
        goto loc_8235E748;'''),
        ('loc_8235E748:', 'loc_8235E748:\n    batch.check(base);'),
    ):
        if code.count(anchor) != 1:
            raise ValueError(f'unexpected placement loop near {anchor}')
        code = code.replace(anchor, replacement)
    return code
