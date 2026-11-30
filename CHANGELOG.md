# Changelog — licmt

Versions follow semantic versioning for the *tool*. The *bitstream* has its own version number
(currently LICT 1); any change that alters the produced bytes requires a new bitstream version.

## 1.0.0 — 2026-11-30
First versioned release. Bitstream **LICT 1**.
- Tiled container (default 512×512), one independent model per tile, multi-process encoding/decoding (`-j`).
- Recursive least-squares predictor weights re-solved every 4 pixels instead of every pixel (≈2× faster, +0.04% size).
- `--version` reports tool and bitstream version.
- Compile-time guards against `-ffast-math` and x87 math.
- Reproducibility self-test (`tests/selftest.py`) and conformance vectors (`tests/run_vectors.py`).

## Pre-1.0 history (unversioned, not compatible with LICT 1)
- `licm` single-stream prototype (`.licm` files). Same model, no tiling, weights re-solved every pixel.
