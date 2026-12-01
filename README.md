# licmt

Lossless compressor for camera sensor data (Bayer mosaics), plus 8/16-bit grayscale and RGB images.
It prioritises compression ratio over speed: on raw sensor data it typically beats the
lossless compression built into cameras by 5–30%, at roughly 0.1–0.3 MB/s per core.

licmt is the codec underneath **rawarch**, but it is a standalone tool and knows nothing about
camera file formats: it compresses PGM/PPM images.

> **Note: this code is vibe-coded.** It was written largely with an AI assistant, and I'm well aware of it:
> I don't claim to understand every line. The plan is to rewrite it in Zig, slowly, step by step, actually
> understanding what I'm doing along the way (see `docs/PORTING_TO_ZIG.md`). Until then, trust the tests, not the author.

## Build and test

**Linux / macOS**
```bash
make          # builds ./licmt  (C11 compiler, 64-bit; links pthreads)
make test     # reproducibility self-test + bitstream conformance vectors: BOTH must pass
./licmt --version
```

**Windows (native)**
```bat
build-windows.bat               :: needs MinGW-w64 gcc on PATH (MSYS2, WinLibs) or set CC=clang
python tests\selftest.py
python tests\run_vectors.py
```
Or cross-compile from Linux/macOS: `make windows` produces a static `licmt.exe` that depends only on
`KERNEL32.dll` and `msvcrt.dll`. **Whatever produced the .exe, run both tests on the Windows machine before use.**
MSVC is untested: if you use it, compile as C11 with `/O2 /fp:precise` (never `/fp:fast` or `/fp:contract`;
the source refuses both) and the tests decide.

**Never change the compiler flags.** See "Reproducibility" below.

## Usage

```bash
licmt c [-b] [-t TILE] [-j JOBS] input.pgm|ppm output.lict     # compress
licmt d [-j JOBS] input.lict output.pgm|ppm                    # decompress
```

- `-b`: input is a Bayer mosaic (single-channel PGM, even width and height). Strongly recommended for raw data.
- `-t TILE`: tile side in pixels (even, ≥ 16; default 512). Larger tiles give slightly better ratio but less parallelism. The tile size is stored in the file; the decoder doesn't need it.
- `-j JOBS`: worker threads (default: all cores). **Does not affect the output**: any `-j` produces identical bytes. Each thread holds one model (~135 MB), so RAM ≈ 135 MB × threads plus the image.

Supported inputs: PGM (P5) and PPM (P6), maxval up to 65535.

## How it works (short version)

The image is cut into tiles, each compressed independently with a fresh model (which is what allows parallelism).
All model state lives in a per-thread `Model` struct that is reset at the start of every tile.
Inside a tile, Bayer data is split into four colour planes; each pixel is predicted by blending ~13–15
predictors (fixed, NLMS-adaptive, recursive least squares, inter-channel), the residual is decomposed into
binary decisions, and those are coded with context-mixing models, logistic mixers, APM/SSE stages and a
32-bit binary arithmetic coder. Details: `docs/FORMAT.md`.

## Reproducibility (read this)

The model uses IEEE-754 double arithmetic. Encoder and decoder must perform *exactly* the same operations in
the same order, on every machine, forever, otherwise archives become unreadable. This holds only if:

- no FMA contraction (`-ffp-contract=off`),
- no `-ffast-math` or similar reassociation,
- no x87 80-bit arithmetic (64-bit builds or SSE2 math only).

The source refuses to compile with `-ffast-math` or x87 math. FMA contraction cannot be detected at compile time,
which is why `tests/selftest.py` exists: it was verified during development that a `-O3 -march=native` build
**without** `-ffp-contract=off` works perfectly on its own but produces a different, incompatible bitstream.

Run `make test` on every new machine, compiler or build configuration.

## Status

- Version: see `VERSION` and `CHANGELOG.md`.
- Bitstream: **LICT 1** (frozen; see `docs/FORMAT.md`).
- Tested: x86-64 Linux (gcc; ThreadSanitizer and AddressSanitizer/UBSan clean). Windows x86-64 build cross-compiled
  with MinGW-w64 gcc 13 compiles and links cleanly but **has not been executed yet**: run the tests on Windows first.
  ARM / Apple Silicon: not yet tested; run `make test` there before relying on it.
- Portable threads: pthreads on Linux/macOS, Win32 threads on Windows.
- A port to Zig is planned: see `docs/PORTING_TO_ZIG.md`.
