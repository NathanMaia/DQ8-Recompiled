"""Find a bash that can run the shell scripts exercised by these tests."""
import functools
import os
from pathlib import Path
import shutil
import subprocess


def _runs(bash):
    try:
        probe = subprocess.run([bash, "-c", "exit 0"], capture_output=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return False
    return probe.returncode == 0


@functools.lru_cache(maxsize=None)
def find_bash():
    """Return the path of a bash that works on this machine, or None.

    On Windows the `bash` on PATH is often the WSL launcher in System32, which cannot
    run scripts given Windows paths, so only Git for Windows' bash is considered: the
    one beside `git` on PATH, then the default install location. Elsewhere the `bash`
    on PATH is used, as before.
    """
    if os.name == "nt":
        candidates = []
        git = shutil.which("git")
        if git:
            candidates += [base / "bin" / "bash.exe" for base in list(Path(git).resolve().parents)[:3]]
        program_files = Path(os.environ.get("ProgramFiles", r"C:\Program Files"))
        candidates.append(program_files / "Git" / "bin" / "bash.exe")
    else:
        found = shutil.which("bash")
        candidates = [Path(found)] if found else []
    for candidate in candidates:
        if candidate.is_file() and _runs(str(candidate)):
            return str(candidate)
    return None
