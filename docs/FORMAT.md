# LICT bitstream, version 1

All multi-byte integers are **big-endian unsigned 32-bit** (`u32`).

## Container

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | magic `LICT` |
| 4 | 1 | bitstream version = `1` |
| 5 | 4 | width `W` (pixels) |
| 9 | 4 | height `H` (pixels) |
| 13 | 1 | channels: 1 (gray/Bayer) or 3 (RGB) |
| 14 | 1 | mode: 0 = gray/RGB, 1 = Bayer mosaic |
| 15 | 4 | maxval (≤ 65535) |
| 19 | 4 | plane permutation `perm[0..3]` (one byte each, see below) |
| 23 | 4 | tile side `T` |
| 27 | 4 | number of tiles `N` |
| 31 | 4·N | compressed length of each tile, in tile order |
| 31+4N | … | tile streams, concatenated in tile order |

The file must end exactly after the last tile stream (decoders reject trailing or missing bytes).

**Tiles** are laid out row-major: for `y = 0, T, 2T, …` and, inside, `x = 0, T, 2T, …`; tile size is
`min(T, W−x) × min(T, H−y)`. `N` must equal the number of tiles implied by `W`, `H`, `T`.
For Bayer mode `W`, `H` and `T` are even, so every tile starts on the same CFA phase.

**Plane permutation** is chosen once by the encoder for the whole image (not per tile):
- Bayer: compare Σ|p(0,0) − p(1,1)| with Σ|p(0,1) − p(1,0)| over all 2×2 cells. If the first is ≤ the second,
  `perm = {0,3,1,2}`, else `perm = {1,2,0,3}`. (The pair on the diagonal with the smaller difference is
  assumed to be the two greens and is coded first.)
- RGB: `{1,0,2,3}` (green first). Gray: `{0,1,2,3}`.

## Tile stream

Each tile is coded with a **freshly initialised model**: no state is shared between tiles. This is what makes
parallel encoding/decoding possible and why the output does not depend on the number of workers.

The tile stream is the output of a 32-bit binary arithmetic coder (`x1`, `x2` range; four flush bytes at the end)
driven by the context-mixing model in `src/licmt.c` (`setup_planes`, `split`, `process`, `merge`,
`code_residual`, `code_bit`, `ols_upd`, mixers, APMs).

**The model is specified normatively by the reference implementation `src/licmt.c` at tag `v1.0.0`.**
There is no independent prose specification of the model: any re-implementation must be validated
bit-for-bit against the reference with `tests/run_vectors.py` and `tests/selftest.py`.

## Compatibility rules

- Any change to the model, its constants (`#define`s such as `NM`, `HBITS`, `OLSK`, `MSH`, `WINIT`, `LR`, …),
  the order of floating-point operations, or the container layout **changes the bitstream** and requires
  incrementing the version byte. Decoders must reject versions they don't implement.
- Decoders for version 1 must remain available for as long as LICT 1 archives exist.
