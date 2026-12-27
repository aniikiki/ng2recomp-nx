"""Compare the built ARM64 placement loop with the user's generated TU3 code.

Run inside the Linux arm64 build container after the smoke target is built.
The transient test translation unit and process data stay local.
"""
import json
from pathlib import Path
import platform
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
HOST = ROOT / 'out/nx/host'
GUEST = ROOT / 'generated/default'
PRELUDE = '''
#include "ng2_pch.h"
#include "packaging/switch/instance_stream.h"
#include "packaging/switch/native_vmx.h"
#include "packaging/switch/diagnostics.h"
namespace ng2::nx {
int64_t StartPlacementBatch() { return 0; }
void FinishPlacementBatch(int64_t, uint32_t) {}
}
static unsigned long nativeGroups;
'''


def generate():
    assignments = json.loads((GUEST / 'codegen.partition.json').read_text())['assignments']

    def function(address):
        part = GUEST / f'ng2_recomp.{assignments[address]}.cpp'
        return part.read_text().split(f'DEFINE_REX_FUNC(sub_{address}) {{', 1)[1].split('\n}', 1)[0]

    yield PRELUDE
    for address in ('83979B70', '837F1120', '837F11C8', '8234BF58', '82342F30',
                    '8233F5E0', '8233F768', '8235D210'):
        yield f'REX_EXTERN(sub_{address}) {{\n{function(address)}\n}}'
    built = (HOST / 'visibility.cpp').read_text().split('REX_EXTERN(sub_8235E1A0) {', 1)[1]
    native = built.split('  if (ng2::nx::NativeEnabled()) {', 1)[1].split('    return;\n  }\n#endif', 1)[0]
    # Enter after the shared animation pass. Only the object and zero
    # registers are live here. Check the *writing* path without smoke hooks.
    for name, body in [('stock', function('8235E1A0')), ('fast', native)]:
        head = body[:body.index('r12.u64 = ctx.lr;')]
        tail = body[body.index('loc_8235E580:'):]
        if name == 'fast':
            jump = 'goto loc_8235E748;'
            if tail.count(jump) != 2 or 'batch.placement(' not in tail:
                raise ValueError('review the changed TU3 inner loop')
            tail = tail.replace(jump, '{ ++nativeGroups; goto loc_8235E748; }', 1)
        yield f'REX_EXTERN({name}) {{\n{head}\nr21.u64=0; r31.u64=ctx.r3.u64;\n{tail}\n}}'
    yield '#include "packaging/switch/host/instance_oracle.cpp"'


def main():
    if platform.machine().lower() not in ('aarch64', 'arm64'):
        raise SystemExit('requires an ARM64 Linux build')
    lines = subprocess.check_output(['ninja', '-C', HOST, '-t', 'commands', 'ng2_smoke'], text=True)
    args = shlex.split(next(line for line in lines.splitlines() if line.endswith(f' -c {HOST}/visibility.cpp')))
    flags = [arg for arg in args[:args.index('-MD')] if 'NG2_NX_SMOKE' not in arg]
    with tempfile.TemporaryDirectory(prefix='placement-', dir=HOST) as tmp:
        exe = Path(tmp) / 'oracle'
        source = exe.with_suffix('.cpp')
        source.write_text('\n'.join(generate()))
        subprocess.run([*flags, '-o', exe, source], cwd=HOST, check=True)
        subprocess.run([exe], cwd=ROOT, check=True)


if __name__ == '__main__':
    main()
