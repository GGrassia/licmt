# licmt - lossless compressor for Bayer sensor mosaics
# -ffp-contract=off is MANDATORY: it forbids fusing a*b+c into FMA instructions,
# which would change floating-point results between machines and break bitstream compatibility.
CC ?= cc
CFLAGS = -O2 -ffp-contract=off -fno-fast-math -std=gnu11

licmt: src/licmt.c
	$(CC) $(CFLAGS) -o licmt src/licmt.c -lm

test: licmt
	python3 tests/selftest.py
	python3 tests/run_vectors.py

clean:
	rm -f licmt

.PHONY: test clean
