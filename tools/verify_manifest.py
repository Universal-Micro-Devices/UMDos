#!/usr/bin/env python3
"""Verify RELEASE-MANIFEST.SHA256 for this release snapshot."""
import hashlib
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST = os.path.join(ROOT, "RELEASE-MANIFEST.SHA256")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    if not os.path.isfile(MANIFEST):
        print("missing", MANIFEST)
        return 2
    bad = 0
    n = 0
    with open(MANIFEST, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            digest, rel = line.split("  ", 1)
            path = os.path.join(ROOT, rel.replace("/", os.sep))
            n += 1
            if not os.path.isfile(path):
                print("MISSING", rel)
                bad += 1
            elif sha256_file(path) != digest:
                print("CHANGED", rel)
                bad += 1
    print("%d/%d files OK" % (n - bad, n))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
