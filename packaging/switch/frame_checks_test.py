"""Exercise the bounded handoff queues and the patched Switch page reader."""
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
source = here.parents[1] / 'out/nx/ref/Lazarus/sdk/src/core/guest_memory_switch.cpp'
sdk = source.read_text()
check = sdk.index('bool RexGmReadOnlyAlias(')
query = sdk.index('bool RexGmQueryProtect(', check)
first = sdk.index('bool RexGmTryCopyPages(')
last = sdk.index('void* RexGmShadowFor(', first)
batch = sdk.index('bool RexGmReadOnlyBatch(')
batch_end = sdk.index('}  // extern "C"', batch)
with tempfile.TemporaryDirectory() as temp:
    files = Path(temp)
    (files / 'tryread.inc').write_text(sdk[check:query] + sdk[first:last] + sdk[batch:batch_end])
    exe = files / 'checks'
    subprocess.run(['g++', '-std=c++20', '-O2', '-pthread', '-I', files,
                    here / 'frame_checks_test.cpp', '-o', exe], check=True)
    subprocess.run([exe], check=True, timeout=30)
