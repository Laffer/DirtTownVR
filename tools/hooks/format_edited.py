"""Claude Code hook (PostToolUse on Edit / Write, see .claude/settings.json): formats the C++ file an agent just changed
with clang-format, so its edits always follow .clang-format. Reads the hook's JSON from stdin; never blocks the edit."""
import json
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]


def main():
    try:
        event = json.load(sys.stdin)
    except ValueError:
        return 0
    path = (event.get("tool_input") or {}).get("file_path")
    if not path:
        return 0
    p = pathlib.Path(path).resolve()
    if p.suffix not in {".cpp", ".h", ".inl"} or not p.exists() or ROOT not in p.parents:
        return 0
    cf = shutil.which("clang-format") or r"C:\Program Files\LLVM\bin\clang-format.exe"
    if not pathlib.Path(cf).exists() and not shutil.which("clang-format"):
        print("format_edited: clang-format not found (python -m pip install -r tools/requirements-lint.txt)",
              file=sys.stderr)
        return 0
    subprocess.run([cf, "-i", "--style=file", str(p)], cwd=ROOT)
    return 0


if __name__ == "__main__":
    sys.exit(main())
