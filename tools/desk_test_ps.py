import os
import re
import subprocess
import sys
import tempfile

tools_dir = os.path.dirname(os.path.abspath(__file__))
repo_root = os.path.dirname(tools_dir)
sys.path.insert(0, tools_dir)
from elf_info import require

HELPER_CODE = """\
import sys
b = sys.stdin.buffer.read()
lines = b.split(b'\\n')
# PowerShell appends \\r\\n to the final piped string; all earlier lines must have 0 CR
for idx, ln in enumerate(lines[:-2]):
    if b'\\r' in ln:
        print(f'ERROR: CR on line {idx+1}: {ln!r}', file=sys.stderr)
        sys.exit(1)
nonempty = [ln for ln in lines if ln.strip()]
if not nonempty or not nonempty[-1].startswith(b'#'):
    print(f'ERROR: Expected trailing # comment, got {nonempty[-1:]!r}', file=sys.stderr)
    sys.exit(1)
print(f'  block {sys.argv[1]}: OK ({len(b)} B, 0 CR on cmds, dquotes={b.count(34)}, squotes={b.count(39)})')
"""

if len(sys.argv) > 1:
    targets = sys.argv[1:]
else:
    targets = [os.path.join(repo_root, n) for n in ("README.md", "docs/verifying.md", "docs/building.md")]
    for cand in (
        os.path.join(repo_root, "CAR_TEST_SHEET.md"),
        os.path.join(os.path.dirname(repo_root), "CAR_TEST_SHEET.md"),
    ):
        if os.path.exists(cand):
            targets.append(cand)
            break

fd, helper = tempfile.mkstemp(prefix="_ps_stdin_check_", suffix=".py")
try:
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(HELPER_CODE)

    total = 0
    for md_path in targets:
        require(os.path.exists(md_path), f"Missing markdown file: {md_path}")
        txt = open(md_path, encoding="utf-8").read()
        blocks = re.findall(r"```powershell\n(.*?)\n```", txt, re.S)
        print(f"=== Desk-testing {len(blocks)} PowerShell blocks in {os.path.basename(md_path)} ===")
        for idx, blk in enumerate(blocks, 1):
            total += 1
            if "| adb shell su" in blk:
                ps_cmd = blk.replace("| adb shell su", f'| & "{sys.executable}" "{helper}" {idx}')
                r = subprocess.run(
                    ["powershell", "-NoProfile", "-Command", ps_cmd],
                    capture_output=True, text=True,
                )
                require(r.returncode == 0, f"{md_path} block {idx} failed:\nSTDERR: {r.stderr}\nSTDOUT: {r.stdout}")
                print(r.stdout.strip())
            else:
                r = subprocess.run(
                    [
                        "powershell", "-NoProfile", "-Command",
                        f"[scriptblock]::Create(@'\n{blk}\n'@) | Out-Null; Write-Output '  block {idx}: syntax OK'",
                    ],
                    capture_output=True, text=True,
                )
                require(r.returncode == 0, f"{md_path} block {idx} parse failed:\n{r.stderr}")
                print(r.stdout.strip())

    print(f"\nALL {total} POWERSHELL BLOCKS DESK-TESTED OK!")
finally:
    if os.path.exists(helper):
        os.remove(helper)
