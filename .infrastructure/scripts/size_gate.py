#!/usr/bin/env python3
"""Size gate: сверяет секции ELF с лимитами из size_limits.conf.

Usage: size-gate.py [path/to/elf] [-v | --verbose]
"""
import subprocess, sys, os

CONF = os.path.join(os.path.dirname(__file__), "size_limits.conf")
args = [a for a in sys.argv[1:] if a not in ("-v", "--verbose")]
verbose = len(args) != len(sys.argv) - 1
elf = args[0] if args else "build/kernel.elf"

limits = {}
with open(CONF) as f:
    for line in f:
        line = line.split("#")[0].strip()
        if line and "=" in line:
            k, v = (s.strip() for s in line.split("=", 1))
            limits[k] = int(v)

out = subprocess.run(["riscv64-unknown-elf-size", "-A", elf],
                     capture_output=True, text=True, check=True)

sections = []
total = 0
for line in out.stdout.splitlines():
    parts = line.split()
    if len(parts) != 3 or not parts[0].startswith("."):
        continue
    name, size = parts[0], int(parts[1])
    total += size
    if name in limits or verbose:
        sections.append((name, size, limits.get(name)))

W = 10  # ширина колонки размера

def kib(n):
    return f"{n/1024:.1f} KiB".rjust(W)

rows = []
fail = False
for name, size, lim in sections:
    if lim:
        pct = size / lim
        bar = "█" * round(pct * 10) + "·" * (10 - round(pct * 10))
        flag = "OK" if size <= lim else "FAIL"
        fail = fail or size > lim
        rows.append(f"{name:<30} {kib(size)} / {kib(lim)}     {bar} {pct:4.0%}  {flag}")
    else:
        rows.append(f"{name:<30} {kib(size)}   (вне бюджета)")

print(f"[SIZE] {'СЕКЦИЯ':<30} {'РАЗМЕР':^{W+17}}  {'ЗАГРУЗКА':^10}  СТАТУС")
print("-" * 68)
for r in rows:
    print("[SIZE] " + r)
if verbose:
    print("-" * 68)
    print(f"[SIZE] {'ИТОГО':<20} {kib(total)}")

sys.exit(1 if fail else 0)
