#!/usr/bin/env python3
"""
licmt reproducibility self-test. RUN IT ON EVERY MACHINE AND AFTER EVERY (RE)BUILD.

Generates a synthetic Bayer image using integer arithmetic only, compresses it and compares the
SHA-256 of the compressed stream with the one produced by the reference build. If it matches,
this build emits exactly the same bits as the reference: archives made elsewhere will decode here,
and vice versa. A mismatch means the build is NOT compatible (typically: FMA contraction or
-ffast-math) and must not be used to create or read archives.
"""
import hashlib, os, subprocess, sys, tempfile


def _default_licmt(here):
    base = os.path.join(here, "..", "licmt")
    return base + ".exe" if os.name == "nt" or (not os.path.exists(base) and os.path.exists(base + ".exe")) else base

EXPECTED = "fe54a7d05ceda71b21138646f85b180e3e3d14127117e67822899ce7367d95ae"
W = H = 512


def synth():
    # rumore pseudo-casuale (LCG a 32 bit) sopra sfumature e bordi: tutto in aritmetica intera
    x = 12345
    out = bytearray()
    for y in range(H):
        for c in range(W):
            x = (1103515245 * x + 12345) & 0x7FFFFFFF
            base = 2048 + (y * 9 + c * 5) % 3000 + (4000 if (c // 64 + y // 64) % 2 else 0)
            v = base + ((x >> 8) % 401) - 200 + (300 if (y & 1) ^ (c & 1) else 0)
            v = max(0, min(16383, v))
            out += bytes((v >> 8, v & 255))
    return b"P5\n%d %d\n16383\n" % (W, H) + bytes(out)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    licmt = os.environ.get("LICMT", os.environ.get("RAWARCH_LICMT", _default_licmt(here)))
    if not os.path.exists(licmt):
        sys.exit("licmt not found: run 'make' first (or set LICMT=/path/to/licmt)")
    with tempfile.TemporaryDirectory() as td:
        src, comp, back = (os.path.join(td, n) for n in ("s.pgm", "s.lict", "b.pgm"))
        open(src, "wb").write(synth())
        subprocess.run([licmt, "c", "-b", "-t", "256", "-j", "2", src, comp], check=True, capture_output=True)
        subprocess.run([licmt, "d", "-j", "2", comp, back], check=True, capture_output=True)
        h = hashlib.sha256(open(comp, "rb").read()).hexdigest()
        same = open(src, "rb").read() == open(back, "rb").read()
    print("round-trip identical:", "YES" if same else "NO")
    print("hash obtained:       ", h)
    print("hash expected:       ", EXPECTED)
    if same and h == EXPECTED:
        print("OK: this licmt build is bit-compatible with the reference.")
        return 0
    print("WARNING: this build is NOT compatible. Do not use it to create or read archives.")
    return 1


if __name__ == "__main__":
    sys.exit(main())
