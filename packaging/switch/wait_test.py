"""Run the pinned Switch SDK's wait code on the container CPU."""
from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
source = here.parents[1] / "out/nx/ref/Lazarus/sdk/src/core/threading_posix.cpp"
sdk = source.read_text()


def section(start, end):
    first = sdk.index(start)
    return sdk[first:sdk.index(end, first)]


# Keep the SDK's actual wait functions, including its Switch-specific timeouts.
# Host stubs in wait_test.cpp replace only the surrounding thread/handle APIs.
with tempfile.TemporaryDirectory() as tmp:
    directory = Path(tmp)
    (directory / "conditions.inc").write_text(
        section("struct WakePoint {", "template <>\nclass PosixCondition<Mutant>"))
    (directory / "waits.inc").write_text(
        section("thread_local PosixCondition<Thread>* current_thread_condition_",
                "// This wraps a condition object") +
        section("static WaitResult WaitAlertable(", "// Sleeps (alertably)"))
    exe = directory / "wait_test"
    subprocess.run(["g++", "-std=c++20", "-O2", "-pthread", *sys.argv[1:], "-I", directory,
                    here / "wait_test.cpp", "-o", exe], check=True)
    subprocess.run([exe], check=True, timeout=30)
