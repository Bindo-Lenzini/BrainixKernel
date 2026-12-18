#!/bin/sh
# BrainixKernel — check-abi.sh
#
# Guard the published user/kernel ABI (Roadmap 2.0 item 6).
#
# 1. Every SYS_* number in the kernel (src/syscall.h) and userland
#    (user/user.h) headers must exist in include/brainix_abi.h with the same
#    value. The ABI header is the frozen table; the implementation headers may
#    not silently drift from it.
# 2. BRAINIX_ABI_SYS_MAX must be the largest SYS_* number in the frozen table.
# 3. The frozen snapshot (scripts/abi-frozen.txt) must match the current
#    syscall/capability tables. Changing an ABI value therefore requires an
#    explicit version bump plus `scripts/check-abi.sh --update`.
#
# Usage: scripts/check-abi.sh [--update]
# Exit status: 0 = ABI is consistent, 1 = drift detected.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$script_dir/.." && pwd)

exec python3 - "$root" "$@" <<'PY'
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])
update = "--update" in sys.argv[2:]

def parse_defines(path):
    values = {}
    for line in path.read_text().splitlines():
        m = re.match(r"\s*#define\s+([A-Za-z_]\w*)\s+(\d+)\b", line)
        if m:
            values[m.group(1)] = int(m.group(2))
    return values

def parse_cap_rights(path):
    # CAP_RIGHT_* are (1u << n) bitmasks; CAP_RIGHT_ALL is an OR of others.
    values = {}
    for line in path.read_text().splitlines():
        m = re.match(r"\s*#define\s+(CAP_RIGHT_\w+)\s+\(?1u?\s*<<\s*(\d+)\)?", line)
        if m:
            values[m.group(1)] = 1 << int(m.group(2))
            continue
        m = re.match(r"\s*#define\s+(CAP_RIGHT_\w+)\s+(\d+)\b", line)
        if m:
            values[m.group(1)] = int(m.group(2))
    return values

def parse_cap_types(path):
    # CAP_TYPE_* are enum constants (explicit and auto-incremented).
    text = path.read_text()
    m = re.search(r"typedef\s+enum\s*\{(.*?)\}\s*cap_type_t;", text, re.S)
    if not m:
        return {}
    values = {}
    nxt = 0
    body = re.sub(r"//[^\n]*", "", m.group(1))
    for item in body.split(","):
        item = item.strip()
        if not item:
            continue
        if "=" in item:
            name, raw = item.split("=", 1)
            name, raw = name.strip(), raw.strip()
            if not re.fullmatch(r"\d+", raw):
                continue
            nxt = int(raw)
        else:
            name = item
        if name.startswith("CAP_TYPE_"):
            values[name] = nxt
        nxt += 1
    return values

abi = parse_defines(root / "include" / "brainix_abi.h")
kernel_sys = parse_defines(root / "src" / "syscall.h")
user_sys = parse_defines(root / "user" / "user.h")
cap_rights = parse_cap_rights(root / "include" / "cap.h")
cap_types = parse_cap_types(root / "include" / "cap.h")
ipc_rights = {k: v for k, v in user_sys.items()
              if k.startswith("FD_RIGHT_") or k.startswith("IPC_RIGHT_")}

errors = []

# 1. The implementation headers must agree with the frozen table.
for name, value in kernel_sys.items():
    if not name.startswith("SYS_"):
        continue
    if name not in abi:
        errors.append(f"{name} is defined in src/syscall.h but missing from include/brainix_abi.h")
    elif abi[name] != value:
        errors.append(f"{name}: src/syscall.h={value}, include/brainix_abi.h={abi[name]}")

for name, value in user_sys.items():
    if not name.startswith("SYS_"):
        continue
    if name not in abi:
        errors.append(f"{name} is defined in user/user.h but missing from include/brainix_abi.h")
    elif abi[name] != value:
        errors.append(f"{name}: user/user.h={value}, include/brainix_abi.h={abi[name]}")

# Every frozen SYS_* must have an implementation; the reverse direction catches
# a table entry that was never wired up.
for name, value in abi.items():
    if name.startswith("SYS_") and name not in kernel_sys:
        errors.append(f"{name}={value} is frozen in include/brainix_abi.h but absent from src/syscall.h")

# 2. The advertised maximum must match the table.
sys_max = max((v for n, v in abi.items() if n.startswith("SYS_")), default=0)
if abi.get("BRAINIX_ABI_SYS_MAX") != sys_max:
    errors.append(
        f"BRAINIX_ABI_SYS_MAX={abi.get('BRAINIX_ABI_SYS_MAX')} but the largest SYS_* is {sys_max}")

# 3. Compare against the frozen snapshot.
snapshot_path = root / "scripts" / "abi-frozen.txt"
version = "{}.{}.{}".format(
    abi.get("BRAINIX_ABI_VERSION_MAJOR", 0),
    abi.get("BRAINIX_ABI_VERSION_MINOR", 0),
    abi.get("BRAINIX_ABI_VERSION_PATCH", 0))

rows = []
rows.extend(sorted(abi.items(), key=lambda kv: (kv[0])))
rows.extend(sorted(cap_rights.items()))
rows.extend(sorted(cap_types.items()))
rows.extend(sorted(ipc_rights.items()))

lines = [
    "# BrainixKernel frozen ABI snapshot. Do not edit by hand.",
    "# Regenerate with scripts/check-abi.sh --update after bumping",
    "# BRAINIX_ABI_VERSION in include/brainix_abi.h.",
    f"# version {version}",
]
lines.extend(f"{name} {value}" for name, value in rows if name.startswith(
    ("SYS_", "CAP_RIGHT_", "CAP_TYPE_", "FD_RIGHT_", "IPC_RIGHT_")))
expected = "\n".join(lines) + "\n"

if update:
    snapshot_path.write_text(expected)
    print(f"check-abi: wrote {snapshot_path.relative_to(root)} (version {version})")

if not snapshot_path.exists():
    errors.append(f"missing frozen snapshot {snapshot_path.relative_to(root)}; run scripts/check-abi.sh --update")
else:
    actual = snapshot_path.read_text()
    if actual != expected:
        errors.append(
            "scripts/abi-frozen.txt is out of date; an ABI value changed. "
            "Bump BRAINIX_ABI_VERSION and run scripts/check-abi.sh --update.")

if errors:
    print("check-abi: ABI drift detected:", file=sys.stderr)
    for err in errors:
        print(f"  - {err}", file=sys.stderr)
    sys.exit(1)

print(f"check-abi: ABI v{version} consistent "
      f"({sum(1 for n in abi if n.startswith('SYS_'))} syscalls, "
      f"{len(cap_rights)} cap rights, {len(cap_types)} cap types)")
PY
