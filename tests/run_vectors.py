#!/usr/bin/env python3
"""
Bitstream conformance test for licmt (and for any port of it, e.g. the planned Zig version).

For every vector in tests/vectors/vectors.json:
  1. ENCODE: compressing the input with the listed options must produce a byte-identical .lict;
  2. DECODE: decompressing the reference .lict must reproduce the input byte for byte.
Both directions must pass for a build to be considered conformant with LICT bitstream 1.
The number of worker processes (-j) must not affect the output, so each vector is encoded twice.
"""
import json, os, subprocess, sys, tempfile


def _default_licmt(here):
    base = os.path.join(here, "..", "licmt")
    return base + ".exe" if os.name == "nt" or (not os.path.exists(base) and os.path.exists(base + ".exe")) else base

here = os.path.dirname(os.path.abspath(__file__))
licmt = os.environ.get("LICMT", _default_licmt(here))
vdir = os.path.join(here, "vectors")
spec = json.load(open(os.path.join(vdir, "vectors.json")))
fails = 0
with tempfile.TemporaryDirectory() as td:
    for v in spec["vectors"]:
        src = os.path.join(vdir, v["input"]); ref = os.path.join(vdir, v["expected"])
        ok = True
        for jobs in ("1", "3"):
            out = os.path.join(td, "o.lict")
            r = subprocess.run([licmt, "c"] + v["options"] + ["-j", jobs, src, out], capture_output=True)
            ok &= r.returncode == 0 and open(out, "rb").read() == open(ref, "rb").read()
        back = os.path.join(td, "b" + os.path.splitext(src)[1])
        r = subprocess.run([licmt, "d", "-j", "2", ref, back], capture_output=True)
        ok &= r.returncode == 0 and open(back, "rb").read() == open(src, "rb").read()
        print(("PASS " if ok else "FAIL ") + v["input"])
        fails += not ok
print("all vectors passed" if not fails else f"{fails} vector(s) FAILED")
sys.exit(1 if fails else 0)
