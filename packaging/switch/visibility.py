"""Keep TU3's visibility-test registers in locals between PPC calls."""
import re
import sys
from pathlib import Path
from native_vmx import lower, motion

split = sys.argv.index("--motion")
dest, *parts = map(Path, sys.argv[1:split])
output = ['''#include "ng2_pch.h"
#include "packaging/switch/native_vmx.h"
#include <cstdlib>
#include <cstring>
DECLARE_REX_FUNC(sub_837F1120);
''']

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
    pattern = r"\bctx\.([vrf]\d+)\b"
    names = sorted(set(re.findall(pattern, body)))
    body = "#if defined(__aarch64__)\n" + lower(body, address) + "\n#else\n" + body + "\n#endif"
    body = re.sub(pattern, r"reg_\1", body)
    enter = "\n".join(f"    auto reg_{r} = ctx.{r};" for r in names)
    save = "\n".join(f"    ctx.{r} = reg_{r};" for r in names)
    load = "\n".join(f"    reg_{r} = ctx.{r};" for r in names)
    body = body.replace(call, f"save();\n    {call}\n    reload();")
    body = body.replace("return;", "{ save(); return; }")
    output.append(f'''
DECLARE_REX_FUNC({name});
static REX_FUNC(local_{name}) {{
{enter}
  auto save = [&] {{
{save}
  }};
  auto reload = [&] {{
{load}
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

for address, part in zip(sys.argv[split + 1:], parts[2:], strict=True):
    output.append(motion(address, part))
dest.write_text("\n".join(output))
