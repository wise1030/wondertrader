#!/usr/bin/env python3
"""
check_yaml_dupkeys.py — fail on duplicate mapping keys in YAML config files.

Why (2026-12-10): PyYAML/yaml-cpp silently let the LAST duplicate key win.
On 2026-12-09/10 a config edit appended a second `future:` block inside
orderManager instead of replacing the first; the deployed fix was silently
shadowed for 24h and the futures OQM ran in `paired` mode (multi-layer orders).
PyYAML's SafeLoader does not warn by default — this loader raises with line
numbers for every duplicate key at any nesting depth.

Usage:
  python3 scripts/check_yaml_dupkeys.py config.yaml [more.yaml ...]
Exit code: 0 = clean, 1 = duplicate key(s) or parse error, 2 = bad usage.
"""
import sys

try:
    import yaml
except ImportError:
    print("ERROR: PyYAML not installed. Run: pip install pyyaml")
    sys.exit(1)


class DupKeyLoader(yaml.SafeLoader):
    pass


_dup_errors = []


def _no_dup_construct_mapping(loader, node, deep=False):
    seen = {}
    for key_node, _ in node.value:
        key = loader.construct_object(key_node, deep=True)
        try:
            hash(key)
        except TypeError:
            continue  # non-hashable key (e.g. list) — let SafeLoader report
        if key in seen:
            k_line, k_col = seen[key]
            _dup_errors.append(
                f"duplicate key {key!r} at line {key_node.start_mark.line + 1}, "
                f"col {key_node.start_mark.column + 1} "
                f"(first defined at line {k_line}, col {k_col})"
            )
        seen[key] = (key_node.start_mark.line + 1, key_node.start_mark.column + 1)
    return yaml.SafeLoader.construct_mapping(loader, node, deep)


DupKeyLoader.add_constructor(
    yaml.resolver.BaseResolver.DEFAULT_MAPPING_TAG, _no_dup_construct_mapping
)


def check(path: str) -> bool:
    try:
        _dup_errors.clear()
        with open(path, "r", encoding="utf-8") as f:
            list(yaml.load_all(f, Loader=DupKeyLoader))
        if _dup_errors:
            print(f"FAIL: {path}:\n  " + "\n  ".join(_dup_errors))
            return False
        print(f"OK: {path} (no duplicate keys)")
        return True
    except OSError as e:
        print(f"ERROR: {path}: {e}")
        return False
    except yaml.YAMLError as e:
        print(f"FAIL: {path}: {e}")
        return False


def main(argv):
    if len(argv) < 2:
        print("usage: check_yaml_dupkeys.py <file.yaml> [...]")
        return 2
    ok = all([check(p) for p in argv[1:]])
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
