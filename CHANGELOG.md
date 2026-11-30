# Changelog — licmt

Versions follow semantic versioning for the *tool*. The *bitstream* has its own version number
(currently LICT 1); any change that alters the produced bytes requires a new bitstream version.

## 1.1.0 — 2026-11-30
Bitstream **LICT 1, unchanged**: verified byte-identical against 1.0.0 on all conformance vectors, the self-test,
and a real 33 MP Sony ARW (65.9 MB of sensor data), with 1, 3 and 4 threads.
- Threads instead of `fork()` + shared memory: portable layer over pthreads (Linux/macOS) and Win32 threads (Windows).
- All model state moved from globals into a per-thread `Model` struct, reset at the start of every tile;
  constant tables (`stretch`, `rec`) initialised once and shared read-only. Unused debug accumulators removed.
- Native Windows build: `build-windows.bat`, `make windows` (MinGW-w64 cross-compile), Windows core detection,
  64-bit-safe file reading (no `ftell`), portable `sqrt`, guards against MSVC `/fp:fast` and `/fp:contract`.
- All buffers freed; clean under ThreadSanitizer and AddressSanitizer/UBSan.
- Test scripts find `licmt.exe` on Windows; `.gitattributes` keeps binary test vectors safe from line-ending conversion.
- Messages in English.

## 1.0.0 — 2026-11-30
First versioned release. Bitstream **LICT 1**.
- Tiled container (default 512×512), one independent model per tile, multi-process encoding/decoding (`-j`).
- Recursive least-squares predictor weights re-solved every 4 pixels instead of every pixel (≈2× faster, +0.04% size).
- `--version` reports tool and bitstream version.
- Compile-time guards against `-ffast-math` and x87 math.
- Reproducibility self-test (`tests/selftest.py`) and conformance vectors (`tests/run_vectors.py`).

## Pre-1.0 history (unversioned, not compatible with LICT 1)
- `licm` single-stream prototype (`.licm` files). Same model, no tiling, weights re-solved every pixel.
