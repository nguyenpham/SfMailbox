#!/bin/sh
# Builds the SfMailbox variants into out/: sfmb.exe (release), sfmb-canon.exe
# (-DMB_CANONICAL_ORDER, for the exactness check) and sfmb-debug.exe (asserts);
# 'base' builds the bitboard baseline (baseline/src) into out/sfbb.exe and
# out/sfbb-canon.exe. Every build starts with 'make clean': the Makefile does
# not rebuild objects when only EXTRACXXFLAGS change, so a stale canonical
# object could otherwise slip into a release build.
# 'scalar' builds out/sfmb-scalar.exe with -DMB_NO_SIMD (the plain mailbox) and
# out/sfmb-scanon.exe (-DMB_NO_SIMD -DMB_CANONICAL_ORDER, the scalar exactness check).
# Usage: sh tests/build.sh [release|canon|debug|scalar|base|all]   (from the repo root)
# Windows (MSYS2 GCC, from Git Bash or MSYS2): mingw32-make COMP=mingw OS=Windows_NT.
# Linux / macOS: make with the default compiler. ARCH (default x86-64-avx512icl)
# and JOBS (default 4) can be set in the environment. The outputs keep the .exe
# names on every system, so the test scripts find them the same way.
set -e
[ -d /c/msys64/mingw64/bin ] && export PATH=/c/msys64/mingw64/bin:$PATH
if command -v mingw32-make >/dev/null 2>&1; then
    MAKE="mingw32-make"; MKARGS="COMP=mingw OS=Windows_NT"; EXE=stockfish.exe
else
    MAKE="make"; MKARGS=""; EXE=stockfish
fi
ROOT=$(cd "$(dirname "$0")/.." && pwd)
ARCH=${ARCH:-x86-64-avx512icl}
mk() { mkin src "$@"; }
mkin() { dir=$1; shift; (cd "$ROOT/$dir" && $MAKE clean >/dev/null 2>&1; \
        $MAKE -j${JOBS:-4} build ARCH=$ARCH $MKARGS "$@" > "$ROOT/out/build.log" 2>&1 \
        || { grep -E "error" "$ROOT/out/build.log" | head -20; exit 1; }) }
mkdir -p "$ROOT/out"
what=${1:-all}
if [ "$what" = release ] || [ "$what" = all ]; then mk; cp "$ROOT/src/$EXE" "$ROOT/out/sfmb.exe"; fi
if [ "$what" = canon ] || [ "$what" = all ]; then mk EXTRACXXFLAGS=-DMB_CANONICAL_ORDER; cp "$ROOT/src/$EXE" "$ROOT/out/sfmb-canon.exe"; fi
if [ "$what" = debug ] || [ "$what" = all ]; then mk debug=yes; cp "$ROOT/src/$EXE" "$ROOT/out/sfmb-debug.exe"; fi
if [ "$what" = scalar ] || [ "$what" = all ]; then
    mk EXTRACXXFLAGS=-DMB_NO_SIMD; cp "$ROOT/src/$EXE" "$ROOT/out/sfmb-scalar.exe"
    mk "EXTRACXXFLAGS=-DMB_NO_SIMD -DMB_CANONICAL_ORDER"; cp "$ROOT/src/$EXE" "$ROOT/out/sfmb-scanon.exe"
fi
if [ "$what" = base ] || [ "$what" = all ]; then
    mkin baseline/src; cp "$ROOT/baseline/src/$EXE" "$ROOT/out/sfbb.exe"
    mkin baseline/src EXTRACXXFLAGS=-DMB_CANONICAL_ORDER; cp "$ROOT/baseline/src/$EXE" "$ROOT/out/sfbb-canon.exe"
fi
echo "built: $what"
