#!/bin/bash
#
# Native build of Mednafen under MSYS2, MINGW64 environment (x86_64, msvcrt).
#
# One-time setup (from an MSYS2 MINGW64 or MSYS shell):
#   pacman -S --needed base-devel autoconf automake-wrapper libtool \
#       mingw-w64-x86_64-toolchain mingw-w64-x86_64-SDL2 mingw-w64-x86_64-zlib \
#       mingw-w64-x86_64-libiconv mingw-w64-x86_64-flac
#
# Usage: run from an MSYS2 MINGW64 shell, e.g.
#   bash mswin/build-msys2.sh            # configure (first run) + make all
#   bash mswin/build-msys2.sh clean      # any make target is passed through
#
# Environment overrides:
#   BUILD_DIR=/path     out-of-tree build directory (default: /c/code/mednafen-build-msys2)
#   RECONFIGURE=1       re-run configure even if a Makefile already exists
#
# The source tree is never written to: all object files and generated
# Makefiles live in BUILD_DIR. The binary ends up at BUILD_DIR/src/mednafen.exe.

set -e

if [ "$MSYSTEM" != "MINGW64" ]; then
	echo "Error: run this from an MSYS2 MINGW64 shell (current MSYSTEM='$MSYSTEM')." >&2
	exit 1
fi

# A login shell resets PATH, so put the MINGW64 toolchain and libraries first explicitly.
export PATH="/mingw64/bin:$PATH"

SRC_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$(dirname "$SRC_DIR")/mednafen-build-msys2}"

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

# The sources include <mednafen/xxx.h>, which upstream resolves through
# include/mednafen -> ../src. In this checkout include/mednafen is an empty
# placeholder file, so provide the same include root from the build directory
# with a directory junction (junctions need no admin rights, unlike symlinks).
SHIM_DIR="$BUILD_DIR/shim"
mkdir -p "$SHIM_DIR"
if [ ! -e "$SHIM_DIR/mednafen" ]; then
	powershell.exe -NoProfile -Command "New-Item -ItemType Junction -Path '$(cygpath -w "$SHIM_DIR/mednafen")' -Target '$(cygpath -w "$SRC_DIR/src")' | Out-Null"
fi

if [ ! -f Makefile ] || [ "${RECONFIGURE:-0}" = "1" ]; then
	# --build is set to the mingw triplet as well so configure does not treat
	# this as a cross build (which would skip the -mingw branch in configure.ac)
	# but also does not guess an msys host from config.guess.
	#
	# NLS is disabled: the external MINGW64 libintl.h redirects printf to a
	# __printf__ symbol its DLL does not provide, and the bundled intl/ crashes
	# in gnulib's rwlock code under MINGW64's pthreads (libwinpthread).
	# LIBS puts MINGW64's libiconv ahead of the MSYS2 /usr/lib copy.
	#
	# No -DFLAC__NO_DLL: upstream links FLAC statically, but with MINGW64's
	# libFLAC.dll that define drops dllimport on FLAC data and the resulting
	# 32-bit references fail at startup ("pseudo relocation out of range").
	CPPFLAGS="-DUNICODE=1 -D_UNICODE=1 -I$(cygpath -m "$SHIM_DIR")" \
	LDFLAGS="-static-libstdc++" \
	LIBS="-L$(cygpath -m "${MINGW_PREFIX:-/mingw64}/lib") -liconv" \
	"$SRC_DIR/configure" \
		--build=x86_64-w64-mingw32 \
		--host=x86_64-w64-mingw32 \
		--disable-alsa --disable-jack \
		--disable-nls
fi

if [ $# -eq 0 ]; then
	set -- all
fi

make -j"$(nproc)" "$@"
