"""Watch the real process exit, including Qt, static and DLL teardown."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


def dump_stacks(pid):
    if os.name == "nt":
        cdb = shutil.which("cdb") or (
            Path(os.environ.get("ProgramFiles(x86)", "")) /
            "Windows Kits/10/Debuggers/x64/cdb.exe"
        )
        if Path(cdb).is_file():
            # Invasive attach needs a new target thread, which Windows can
            # refuse once ExitProcess has started shutting down DLLs.
            command = [cdb, "-pv", "-p", str(pid), "-c", "~* kb;q"]
        else:
            command = None
    elif sys.platform == "darwin":
        command = ["sample", str(pid), "1", "-file", "/dev/stdout"]
    else:
        command = None
    if command is None:
        gdb = shutil.which("gdb")
        if not gdb:
            print("No stack debugger found", flush=True)
            return
        command = [gdb, "-nx", "-batch", "-p", str(pid), "-ex", "thread apply all bt"]
    try:
        subprocess.run(command, timeout=15, check=True)
    except (OSError, subprocess.SubprocessError) as error:
        print(f"Stack capture failed: {error}", flush=True)


def main():
    # Regular files avoid waiting for pipe EOF from an inherited handle.
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "output"
        with path.open("wb") as output, path.open("rb") as reader:
            with subprocess.Popen(sys.argv[1:], stdout=output, stderr=output) as child:
                deadline = time.monotonic() + 20
                step = "start test process"
                while True:
                    status = child.poll()
                    for line in reader:
                        message = line.decode(errors="replace").rstrip()
                        print(message, flush=True)
                        if message.startswith("step: "):
                            step = message[6:]
                            deadline = time.monotonic() + 20
                    if status is not None:
                        return status
                    if time.monotonic() >= deadline:
                        print(f"Timed out waiting for {step} (PID {child.pid})", flush=True)
                        try:
                            dump_stacks(child.pid)
                        finally:
                            child.kill()
                        return 1
                    try:
                        child.wait(timeout=0.1)
                    except subprocess.TimeoutExpired:
                        pass


if __name__ == "__main__":
    sys.exit(main())
