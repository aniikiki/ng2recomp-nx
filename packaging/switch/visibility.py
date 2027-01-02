"""Keep TU3's visibility-test registers in locals between PPC calls."""
import re
import sys
from pathlib import Path
from native_stores import native_stores
from native_vmx import (LOCAL_MOTION, REGISTER_CALLS, REGISTER_GROUPS, REGISTER_LEAVES, lower, matrix_inputs, motion, normalize_planes, ortho_planes, visibility_slots,
                        visibility_mode, visibility_splats, visibility_vectors)
from tu3_jobs import READY_SITES, frame_publisher, job_counters
from tu3_lighting import EXPECTED as LIGHT_FUNCS, lighting_queries
from tu3_stages import EXPECTED as STAGE_FUNCS, stage_updates
from tu3_bounds import EXPECTED as BOUNDS_FUNCS, bounds_update
from tu3_effects import EXPECTED as EFFECT_FUNCS, effect_updates
from tu3_angles import EXPECTED as ANGLE_FUNCS, axis_rotations
from tu3_render import render_routine
from tu3_instances import lower_instances, point_stream
from tu3_material import EXPECTED as MATERIAL_FUNCS, material
from tu3_states import EXPECTED as STATE_FUNCS, state_chain

split = sys.argv.index("--motion")
dest, *parts = map(Path, sys.argv[1:split])
output = ['''#include "ng2_pch.h"
#include "packaging/switch/native_vmx.h"
#include "packaging/switch/diagnostics.h"
#include "packaging/switch/visibility_scratch.h"
#include "packaging/switch/instance_stream.h"
#include "packaging/switch/render_pool.h"
#include "packaging/switch/render_rows.h"
#include "packaging/switch/render_math_check.h"
#include <cstdlib>
#include <cstring>

DECLARE_REX_FUNC(sub_837F1120);

''']

# The segment helper has no nested calls. Share the caller's local
# register bank so that each test does not spill and reload it around
# the helper. Keep the scratch stores and the helper's own early exits.
helper = parts[2].read_text().split("DEFINE_REX_FUNC(sub_837F1120) {", 1)[1].split("\n}", 1)[0]
if "ctx," in helper or "REX_CALL" in helper or helper.count("return;") != 3:
    raise ValueError("unexpected segment helper")
pattern = r"\bctx\.([vrf]\d+)\b"
registers = sorted(set(re.findall(pattern, helper)))
# The two vmaddfp operations in the reciprocal refinement consume
# sign-flipped residuals. Splitting them into separate blend tests can
# change the sign of a NaN for a zero-length segment on AArch64. Keep
# the generated SIMD sequence intact and compare *every* segment call,
# including v12, the returned point, and the helper's scratch bytes.
copy_inputs = "\n".join(f"    expected.{r} = ctx.{r};" for r in registers)
compare_outputs = " &&\n        ".join(
    f"!std::memcmp(&expected.{r}, &ctx.{r}, sizeof(ctx.{r}))" for r in registers)
segment = f'''{{
#ifdef NG2_NX_SMOKE
  PPCContext expected;
  unsigned char before[16], after[16];
  auto* tail = REX_RAW_ADDR(ctx.r1.u32 - 16);
  if (ng2::nx::CompareNative()) {{
    std::memcpy(&expected, &ctx, sizeof(ctx));
{copy_inputs}
    std::memcpy(before, tail, sizeof(before));
    const auto control = ctx.fpscr.getcsr();
    __imp__sub_837F1120(expected, base);
    std::memcpy(after, tail, sizeof(after));
    std::memcpy(tail, before, sizeof(before));
    ctx.fpscr.setcsr(control);
  }}
#endif
  // An out-of-line lambda would spill each VMX register to a possibly
  // aliased capture, splitting the reciprocal into separate instructions.
  auto segment = [&]() __attribute__((always_inline)) {{
{helper}
  }};
  segment();
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {{
    static thread_local uint64_t checks;
    ng2::nx::Compared("segment", checks, !std::memcmp(tail, after, sizeof(after)) &&
        {compare_outputs});
  }}
#endif
}}'''
for address, part in zip(("837F11C8", "837F1918"), parts[:2], strict=True):
    name = "sub_" + address
    body = part.read_text().split(f"DEFINE_REX_FUNC({name}) {{", 1)[1].split("\n}", 1)[0]
    # These leaf-heavy tests repeatedly spill the PPC register bank through
    # guest stack stores. Separate local variables let the compiler see the
    # guest stack cannot alias the host context. Keep the same guest loads,
    # stores, labels, floating-point mode switches and arithmetic.
    call = "sub_837F1120(ctx, base);"
    if (body.count(call) != 1 or body.count("return;") != 2 or
            body.count("ctx,") != 1 or "REX_CALL" in body or
            "// stwu r1,-464(r1)" not in body):
        raise ValueError(f"unexpected call or stack layout in {name}")
    native = visibility_slots(body, address)
    def inline_helper(source, replacement):
        source = source.replace("return;", "{ save(); return; }")
        return source.replace(call, replacement)

    body = inline_helper(body, "[&]() {\n" + helper + "\n}();")
    native = visibility_splats(lower(native, address), address)
    native = visibility_vectors(inline_helper(native, segment), address)
    uses_view = address == '837F11C8'
    if uses_view:
        native = normalize_planes(native)
    else:
        native = ortho_planes(native)
    native = visibility_mode(matrix_inputs(native, address), address)
    view = 'REX_RAW_ADDR(ctx.r4.u32)' if uses_view else 'nullptr'
    ortho = 'nullptr' if uses_view else 'REX_RAW_ADDR(0x84c55c30u)'
    constants = [0x8206ee68, 0x8228a1c8, 0x8206758c]
    if not uses_view:
        constants.append(0x8206cc24)
    regular = '\n      '.join(f'ng2::nx::VisibilityScratch::scalarInput(REX_LOAD_U32(0x{p:x}u)) &&'
                              for p in constants)
    guard = ' || (ctx.r4.u32 & 15) || ctx.r4.u32 > 0xffffffc8u' if uses_view else ''
    names = sorted(set(re.findall(pattern, body)))
    body = "#if defined(__aarch64__)\n" + native + "\n#else\n" + body + "\n#endif"
    body = re.sub(pattern, r"reg_\1", body)
    enter = "\n".join(f"    auto reg_{r} = ctx.{r};" for r in names)
    save = "\n".join(f"    ctx.{r} = reg_{r};" for r in names)
    output.append(f'''
DECLARE_REX_FUNC({name});
static REX_FUNC(local_{name}) {{
#if defined(__aarch64__)
  const uint32_t sp = ctx.r1.u32;
  // Keep guest memory ordering if an input overlaps this callee frame.
  auto overlaps = [sp](uint32_t p) {{ return sp - p - 1u < 1024u; }};
  const bool eligible =
#if defined(REX_GUEST_ACCESSES_VOLATILE)
      false;
#else
      !(sp & 15) && sp >= 0x10200 && sp < 0xA0000000 &&
      // Scratch must also be disjoint from the fixed TU3 camera and constants.
      (sp < 0x82000000u || sp >= 0x85a90400u) &&
      !overlaps(ctx.r3.u32) && !overlaps(ctx.r4.u32) && !overlaps(ctx.r5.u32) &&
      !((ctx.r3.u32 & 15) || ctx.r5.u32 > 0xffffffc0u{guard}) &&
      {regular}
      ng2::nx::VisibilityScratch::regularInputs(REX_RAW_ADDR(ctx.r3.u32),
          REX_RAW_ADDR(ctx.r5.u32), {view}, {ortho});
#endif
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {{
    static thread_local uint64_t tests, hits;
    hits += eligible;
    ++tests;
    if (!(tests & (tests - 1)))
      REXLOG_INFO("NG2 NX visibility {address} bounded={{}} total={{}}", hits, tests);
  }}
#endif
  if (!eligible) {{
    __imp__{name}(ctx, base);
    return;
  }}
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {{
    static thread_local bool observed;
    if (!observed) {{
      observed = true;
      REXLOG_INFO("NG2 NX native visibility scratch {address}");
    }}
  }}
#endif
  ng2::nx::VisibilityScratch scratch(REX_RAW_ADDR(sp - 464 + 80));
#endif
{enter}
  auto save = [&]() __attribute__((always_inline)) {{
#if defined(__aarch64__)
    scratch.Save(REX_RAW_ADDR(sp - 464 + 80));
#endif
{save}
  }};
{body}
}}

REX_EXTERN({name}) {{
#ifdef NG2_NX_SMOKE
  if (!ng2::nx::NativeEnabled()) {{ __imp__{name}(ctx, base); return; }}
  // Compare the two executions with identical guest stack and FP control.
  // Include the helper's 16-byte scratch space below the 464-byte frame.
  static const bool verify = [] {{
    const char* enabled = std::getenv("NG2_NX_VERIFY_STATIC");
    return enabled && enabled[0] == '1';
  }}();
  static thread_local uint64_t calls = 0;
  if (verify && (++calls <= 128 || !(calls % 64))) {{
    PPCContext reference;
    std::memcpy(&reference, &ctx, sizeof(ctx));
    unsigned char before[480], after[480];
    auto* frame = REX_RAW_ADDR(ctx.r1.u32 - 480);
    std::memcpy(before, frame, sizeof(before));
    const auto control = ctx.fpscr.getcsr();
    __imp__{name}(reference, base);
    std::memcpy(after, frame, sizeof(after));
    std::memcpy(frame, before, sizeof(before));
    ctx.fpscr.setcsr(control);
    local_{name}(ctx, base);
    if (std::memcmp(&ctx, &reference, sizeof(ctx)) || std::memcmp(frame, after, sizeof(after))) {{
      REXLOG_ERROR("NG2 NX visibility mismatch {address} at {{}}", calls);
      std::abort();
    }}
    if (!(calls & (calls - 1)) && calls >= 128)
      REXLOG_INFO("NG2 NX verified visibility {address} calls={{}}", calls);
    return;
  }}
#endif
  local_{name}(ctx, base);
}}
''')

output.append(frame_publisher(parts[3]))
output.extend(job_counters(parts[4:7]))
for i, address in enumerate(list(READY_SITES)[1:], 7):
    output.append(frame_publisher(parts[i], address))
motion_start = 6 + len(READY_SITES)
render = sys.argv.index("--render", split + 1)
motion_addresses = sys.argv[split + 1:render]
if '82444308' in motion_addresses and '82444148' not in motion_addresses:
    raise ValueError('TU3 scope walk requires a verified nested leaf')
boundary = motion_start + len(motion_addresses)
for address, part in zip(motion_addresses, parts[motion_start:boundary], strict=True):
    direct = (address in LOCAL_MOTION or address in REGISTER_LEAVES or address in REGISTER_CALLS
              or address in REGISTER_GROUPS
              or address in {"837F22B8", "837F38D8", "8235E1A0"})
    code = motion(address, part, wrapped=not direct)
    if address == "8235E1A0":
        code = lower_instances(code, [part, *parts[-5:], parts[0]])
    output.append(code)
material_start = len(parts) - 6 - len(MATERIAL_FUNCS)
state_start = material_start - len(STATE_FUNCS)
effect_start = state_start - len(EFFECT_FUNCS)
angle_start = effect_start - len(ANGLE_FUNCS)
bounds_start = angle_start - len(BOUNDS_FUNCS)
light_start = bounds_start - len(LIGHT_FUNCS)
stage_start = light_start - len(STAGE_FUNCS)
for address, part in zip(sys.argv[render + 1:], parts[boundary:stage_start], strict=True):
    output.append(render_routine(address, part))
output.append(stage_updates(parts[stage_start:light_start]))
output.append(lighting_queries(parts[light_start:bounds_start]))
output.append(bounds_update(parts[bounds_start:angle_start]))
output.append(axis_rotations(parts[angle_start:effect_start]))
output.append(effect_updates(parts[effect_start:state_start]))
output.append(state_chain(parts[state_start:material_start]))
output.append(material(parts[material_start:-6]))
output.append(point_stream([parts[-6], *parts[-2:], parts[0], parts[2]]))
dest.write_text(native_stores("\n".join(output)))
