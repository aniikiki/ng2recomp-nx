"""Attach the ARM64 batch to the existing TU3 pose loop, after animation."""
from hashlib import sha256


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
