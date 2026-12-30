"""Generate revisions at build time, even when HEAD changes without a reconfigure."""
from pathlib import Path
import subprocess
import sys


def revision(path):
    def git(*args):
        return subprocess.check_output(["git", "-C", path, *args], stderr=subprocess.DEVNULL,
                                       text=True).strip()

    try:
        # A header snapshot inside the project may have no Git metadata of its own.
        if Path(git("rev-parse", "--show-toplevel")).resolve() != path.resolve():
            return "unknown"
        commit = git("rev-parse", "--short=12", "HEAD")
        dirty = git("status", "--porcelain", "--untracked-files=no")
        return commit + ("-dirty" if dirty else "")
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


output, project, doc, kernel = map(Path, sys.argv[1:])
revisions = [("PROJECT", project), ("GPU_DOC", project / doc), ("GPU_KERNEL", project / kernel)]
header = "".join(f'#define {name}_REVISION "{revision(path)}"\n' for name, path in revisions)
if not output.exists() or output.read_text() != header:
    output.write_text(header)
