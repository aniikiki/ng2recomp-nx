"""Keep TU3's visibility-test registers in locals between PPC calls."""
import re
import sys
from pathlib import Path
from native_vmx import lower, motion, visibility_slots
from tu3_jobs import frame_publisher, job_counters
from tu3_render import render_routine
from tu3_instances import lower_instances

split = sys.argv.index("--motion")
dest, *parts = map(Path, sys.argv[1:split])
output = ['''#include "ng2_pch.h"
#include "packaging/switch/native_vmx.h"
#include "packaging/switch/diagnostics.h"
#include "packaging/switch/visibility_scratch.h"
#include "packaging/switch/instance_stream.h"
#include "packaging/switch/render_pool.h"
#include "packaging/switch/render_math_check.h"
#include <cstdlib>
#include <cstring>

''']

# The segment helper has no nested calls. Share the caller's local
# register bank so that each test does not spill and reload it around
# the helper. Keep the scratch stores and the helper's own early exits.
helper = parts[2].read_text().split("DEFINE_REX_FUNC(sub_837F1120) {", 1)[1].split("\n}", 1)[0]
if "ctx," in helper or "REX_CALL" in helper or helper.count("return;") != 3:
    raise ValueError("unexpected segment helper")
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
    def inline_helper(source):
        source = source.replace("return;", "{ save(); return; }")
        return source.replace(call, "[&]() {\n" + helper + "\n}();")

    body, native = inline_helper(body), inline_helper(native)
    pattern = r"\bctx\.([vrf]\d+)\b"
    names = sorted(set(re.findall(pattern, body)))
    body = "#if defined(__aarch64__)\n" + lower(native, address) + "\n#else\n" + body + "\n#endif"
    body = re.sub(pattern, r"reg_\1", body)
    enter = "\n".join(f"    auto reg_{r} = ctx.{r};" for r in names)
    save = "\n".join(f"    ctx.{r} = reg_{r};" for r in names)
    output.append(f'''
DECLARE_REX_FUNC({name});
static REX_FUNC(local_{name}) {{
{enter}
#if defined(__aarch64__)
  const uint32_t sp = ctx.r1.u32;
  // Keep guest memory ordering if an input overlaps this callee frame.
  auto overlaps = [sp](uint32_t p) {{ return sp - p - 1u < 1024u; }};
  if ((sp & 15) || sp < 0x10200 || sp >= 0xA0000000 ||
      overlaps(ctx.r3.u32) || overlaps(ctx.r4.u32) || overlaps(ctx.r5.u32)) {{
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
  auto save = [&] {{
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
render = sys.argv.index("--render", split + 1)
motion_addresses = sys.argv[split + 1:render]
boundary = 7 + len(motion_addresses)
for address, part in zip(motion_addresses, parts[7:boundary], strict=True):
    code = motion(address, part, wrapped=address not in {"837F22B8", "837F38D8", "8235E1A0"})
    if address == "8235E1A0":
        code = lower_instances(code, [part, *parts[-5:], parts[0]])
    output.append(code)
for address, part in zip(sys.argv[render + 1:], parts[boundary:-5], strict=True):
    output.append(render_routine(address, part))
dest.write_text("\n".join(output))
