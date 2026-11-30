# Porting licmt to Zig: checklist

The goal of the port is a **bit-identical** implementation of bitstream LICT 1: archives written by the C version
must decode with the Zig version and vice versa. Treat `src/licmt.c` at tag `v1.0.0` as the specification.

## Definition of done

1. `LICMT=/path/to/zig-licmt python3 tests/run_vectors.py` passes (encode byte-identical **and** decode identical).
2. `LICMT=/path/to/zig-licmt python3 tests/selftest.py` passes.
3. Real-file cross test: encode a few real raws with C, decode with Zig, and the reverse; compare with `cmp`.
4. Steps 1–3 repeated on every target platform (x86-64 and ARM64 at least).

## Floating point (the critical part)

- The model uses IEEE-754 `f64` with only `+ − × ÷` and `sqrt` (no `exp`/`log`/`pow`). These are correctly rounded
  in IEEE, so results are portable **if the operation order is identical**.
- Zig's default float mode is strict (no reassociation, no automatic FMA). **Never** use `@setFloatMode(.optimized)`
  in model code, and never use `@mulAdd` where C has `a*b + c`.
- Keep every expression in the same order and grouping as the C source: `(a + b) + c` ≠ `a + (b + c)`.
  Rewriting sums as loops, vectorising (`@Vector`) or "simplifying" formulas will silently change the bitstream.
- The reference C compiles with `-ffp-contract=off`; it never contracts `a*b+c`. Match that.
- `sqrt`: use `@sqrt` (C uses `__builtin_sqrt`). Note the early `return` in the Cholesky step when a pivot is ≤ 0:
  in that case the weights are left unchanged. Replicate exactly.
- float→int conversions: C casts truncate toward zero; `@intFromFloat` also truncates, but traps on out-of-range
  values in safe modes. Check every conversion site.

## Integers

- Signed right shifts on negative values (e.g. in the mixer weight update `(... + (1 << (MSH-1))) >> MSH`)
  are arithmetic in the reference build (gcc/clang). Zig `>>` on signed integers is arithmetic too: keep the types signed.
- Division: C `/` truncates toward zero; use `@divTrunc`, not `@divFloor`.
- Hashing and the arithmetic coder rely on unsigned 32-bit wrap-around: use wrapping operators (`+%`, `*%`, `-%`)
  wherever the C code works with `uint32_t` arithmetic that can overflow.
- Signed overflow is undefined behaviour in C. Build the Zig port in `ReleaseSafe` (or Debug) while testing:
  if it traps on an overflow, the C code is relying on UB at that point and needs investigating before going further.
- Table sizes and integer widths must match exactly (`Slot = {u16 p1, u16 p2, u8 n1, u8 n2}`, hash table sizes from `HBITS`, etc.).

## Structure

- Since 1.1.0 all model state is in one `Model` struct per thread (`model_alloc` / `model_reset` / `model_free`),
  and tiles run on a thread pool. This maps directly onto Zig: one `Model` per `std.Thread`, reset per tile.
  `model_reset` must leave the model exactly as freshly initialised.
- The constant tables (`stretchT`, `rec`) are computed once (`tables_init`) and shared read-only.
  `rec[i] = (int)(65536.0 / (i + 1.6))` is a double division: keep it in `f64` and truncate.
- Tile results must be written in tile order regardless of completion order (`-j` must not affect output).
- Keep the CLI identical (`c`/`d`, `-b`, `-t`, `-j`, `--version`): rawarch calls licmt as a subprocess and parses
  its `--version` output (`licmt X.Y.Z (bitstream LICT N)`).
- Memory: about 135 MB of model tables per thread.

## Things you may change freely

Anything that doesn't touch the produced bytes: I/O, error messages, threading, memory allocation strategy,
PNM parsing robustness. Run the vectors after every change anyway.
