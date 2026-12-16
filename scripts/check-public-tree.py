#!/usr/bin/env python3
"""Public-tree privacy gate: no personal/deployment identifiers in git.

Scans every tracked text file for personal domains, names, private host
paths, private network addresses, real email addresses, and JSON receipts
that recorded a concrete hostname. Denylist literals are assembled from
fragments so this file does not itself trip the gate; the file is also
excluded by path. Exit 1 with file:line hits, 0 when the tree is clean.

Usage: check-public-tree.py [repo-root]   (default: script's parent dir)
"""
import re
import subprocess
import sys
from pathlib import Path

SELF = Path(__file__).resolve()

# Personal / deployment identifiers. Fragmented on purpose (see docstring).
DENY_LITERALS = [
    "guo" + "huasun",            # personal-name domain label
    "xyz" + "69" + ".top",       # personal deployment domain
    "sun" + "ming" + "qiang",    # personal name token
    "byte" + "dance",            # former-employer domain/name
    "cloudflared-" + "nmem",     # private operator service name
]

# Regex rules, also fragmented where the pattern text would self-match.
REGEX_RULES = [
    ("abs-root-path", re.compile("/ro" + "ot/")),
    ("abs-mac-home", re.compile("/Users/[A-Za-z0-9._-]+/")),
    ("abs-linux-home", re.compile("/home/[A-Za-z0-9._-]+/")),
    ("cgnat-ip", re.compile(r"\b100\.(6[4-9]|[7-9][0-9]|1[01][0-9]|12[0-7])\.")),
    ("dc-ipv6", re.compile("fd" + "bd:")),
]

EMAIL_RE = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
EMAIL_ALLOW = re.compile(
    r"@(example\.(com|org|net)|[A-Za-z0-9.-]+\.(invalid|test|local))$"
)
HOSTNAME_FIELD_RE = re.compile(
    r'"(?:declared_hostname|observed_hostname|hostname)"\s*:\s*"([^"]+)"'
)
HOSTNAME_ALLOW = {"benchmark-host", "localhost", "example-host"}


def tracked_files(root: Path):
    out = subprocess.check_output(
        ["git", "-C", str(root), "ls-files"], text=True
    )
    return [root / line for line in out.splitlines() if line]


def scan_file(path: Path):
    hits = []
    try:
        data = path.read_bytes()
    except OSError:
        return hits
    if b"\x00" in data[:8192]:
        return hits  # binary: not a text gate
    text = data.decode("utf-8", errors="ignore")
    for lineno, line in enumerate(text.splitlines(), 1):
        for lit in DENY_LITERALS:
            if lit in line.lower():
                hits.append((lineno, "deny-literal", line))
                break
        else:
            for name, rx in REGEX_RULES:
                if rx.search(line):
                    hits.append((lineno, name, line))
                    break
        for m in EMAIL_RE.finditer(line):
            if not EMAIL_ALLOW.search(m.group(0)):
                hits.append((lineno, "email", line))
                break
        for m in HOSTNAME_FIELD_RE.finditer(line):
            value = m.group(1)
            if value not in HOSTNAME_ALLOW and "<" not in value:
                hits.append((lineno, "recorded-hostname", line))
                break
    return hits


def main():
    root = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else SELF.parent.parent
    files = tracked_files(root)
    bad = 0
    for path in files:
        if path.resolve() == SELF:
            continue
        for lineno, rule, line in scan_file(path):
            bad += 1
            rel = path.relative_to(root)
            print(f"FAIL {rel}:{lineno} [{rule}] {line.strip()[:160]}")
    if bad:
        print(f"check-public-tree: {bad} hit(s) in {len(files)} tracked files")
        return 1
    print(f"check-public-tree: clean ({len(files)} tracked files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
