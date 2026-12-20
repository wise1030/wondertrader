#!/usr/bin/env python3
"""
check_abi_headers.py — T7.2 (remediation 2026-12-11) ABI-hash coverage guard.

The .so ABI version stamp (P2/§2.8) hashes OPTION_CORE_HEADERS. A public
header that is INCLUDED by a listed header but itself missing from the list
does NOT participate in the hash — a stale test binary then passes the ABI
check against a changed .so (the exact false-negative the stamp exists to
prevent). This script computes the transitive #include closure of the listed
headers and fails on any closure member that is missing from the list.

Usage: python3 scripts/check_abi_headers.py [src/WtOptionCore]
Exit 0 = coverage complete; exit 1 = missing headers (printed).
"""
import os
import re
import sys

MODULE = sys.argv[1] if len(sys.argv) > 1 else "src/WtOptionCore"
CMAKE = os.path.join(MODULE, "CMakeLists.txt")

def listed_headers():
    txt = open(CMAKE, encoding="utf-8").read()
    # Strip CMake comment lines FIRST — a ')' inside a comment (e.g.
    # "# T7.1 (remediation): ...") would truncate a naive non-greedy match.
    lines = [ln for ln in txt.split("\n") if not ln.lstrip().startswith("#")]
    txt_nc = "\n".join(lines)
    m = re.search(r"set\(OPTION_CORE_HEADERS(.*?)\)", txt_nc, re.S)
    if not m:
        sys.exit("FATAL: OPTION_CORE_HEADERS not found in " + CMAKE)
    return [ln.strip() for ln in m.group(1).split("\n")
            if re.fullmatch(r"[A-Za-z0-9_/]+\.h", ln.strip())]

def include_dirs():
    """Category sub-directories declared by OPTION_CORE_INCLUDE_DIRS in CMakeLists."""
    txt = open(CMAKE, encoding="utf-8").read()
    lines = [ln for ln in txt.split("\n") if not ln.lstrip().startswith("#")]
    txt_nc = "\n".join(lines)
    out = []
    for m in re.finditer(r"foreach\(_d\s+([^)]+)\)", txt_nc):
        for d in m.group(1).split():
            out.append(os.path.join(MODULE, d))
    return out

def quoted_includes(path):
    out = []
    try:
        txt = open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return out
    for mm in re.finditer(r'#include\s+"([^"]+\.h)"', txt):
        out.append(mm.group(1))
    return out

INCLUDE_DIRS = include_dirs()

def resolve(name, cur_dir):
    for base in (cur_dir, MODULE, *INCLUDE_DIRS, MODULE + "/.."):
        cand = os.path.normpath(os.path.join(base, name))
        if os.path.isfile(cand):
            return cand
    return None

def main():
    listed = set(listed_headers())
    # BFS over the quoted-include closure (headers only, self-references skip).
    seen = set()
    queue = [os.path.join(MODULE, h) for h in listed]
    while queue:
        cur = queue.pop()
        if cur in seen:
            continue
        seen.add(cur)
        for inc in quoted_includes(cur):
            resolved = resolve(inc, os.path.dirname(cur))
            if resolved and resolved not in seen:
                queue.append(resolved)

    rel_seen = {os.path.relpath(p, MODULE) for p in seen}
    missing = sorted(rel_seen - listed)
    if missing:
        print("MISSING from OPTION_CORE_HEADERS (in include closure of listed headers):")
        for h in missing:
            print("  " + h)
        print(f"{len(missing)} header(s) do not participate in the ABI hash — "
              "stale test binaries can pass the check against a changed .so.")
        return 1
    print(f"ABI header coverage OK: {len(listed)} listed headers, "
          f"transitive closure {len(rel_seen)} — no gaps.")
    return 0

if __name__ == "__main__":
    sys.exit(main())
