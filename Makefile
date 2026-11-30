# licmt - lossless compressor for Bayer sensor mosaics
# -ffp-contract=off is MANDATORY: it forbids fusing a*b+c into FMA instructions,
# which would change floating-point results between machines and break bitstream compatibility.
CC ?= cc
CFLAGS = -O2 -ffp-contract=off -fno-fast-math -std=gnu11
LDLIBS = -lm -lpthread

licmt: src/licmt.c
	$(CC) $(CFLAGS) -o licmt src/licmt.c $(LDLIBS)

test: licmt
	python3 tests/selftest.py
	python3 tests/run_vectors.py

# Windows executable, cross-compiled from Linux/macOS with MinGW-w64 (static: needs only KERNEL32 and msvcrt)
WINCC ?= x86_64-w64-mingw32-gcc
windows: licmt.exe
licmt.exe: src/licmt.c
	$(WINCC) $(CFLAGS) -static -o licmt.exe src/licmt.c

clean:
	rm -f licmt licmt.exe

.PHONY: test clean windows
