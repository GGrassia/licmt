@echo off
rem Native Windows build of licmt.
rem Needs MinGW-w64 gcc (e.g. from MSYS2 "mingw-w64-ucrt-x86_64-gcc", or WinLibs) or LLVM clang, on PATH.
rem NEVER change these flags: -ffp-contract=off and no -ffast-math are required for bit-compatible archives.
setlocal
if "%CC%"=="" set CC=gcc
%CC% -O2 -ffp-contract=off -fno-fast-math -std=gnu11 -static -o licmt.exe src\licmt.c
if errorlevel 1 exit /b 1
licmt.exe --version
echo.
echo Now run the tests (Python 3 required):
echo   python tests\selftest.py
echo   python tests\run_vectors.py
endlocal
