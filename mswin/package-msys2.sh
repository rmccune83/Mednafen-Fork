#!/bin/bash
#
# Package the MINGW64 build made by build-msys2.sh as a release zip,
# mednafen-<version>-win64.zip, with SHA256SUMS beside it.
#
# Run from an MSYS2 MINGW64 login shell, after build-msys2.sh has built the
# binary, e.g.
#   bash mswin/package-msys2.sh            # version from Documentation/modules.def
#   bash mswin/package-msys2.sh 1.32.1     # or give the version
#
# Environment overrides:
#   BUILD_DIR=/path   build directory that holds src/mednafen.exe
#                     (default: the same as build-msys2.sh)
#   OUT_DIR=/path     where the zip and SHA256SUMS are written
#                     (default: BUILD_DIR/dist)
#
# The zip holds mednafen.exe (stripped), the MINGW64 DLLs it loads (found by
# reading its import tables, recursively), COPYING, ChangeLog, README and the
# documentation. The BIOS and firmware are not included.

set -e

if [ "$MSYSTEM" != "MINGW64" ]; then
	echo "Error: run this from an MSYS2 MINGW64 shell (current MSYSTEM='$MSYSTEM')." >&2
	exit 1
fi

export PATH="/mingw64/bin:$PATH"

SRC_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$(dirname "$SRC_DIR")/mednafen-build-msys2}"
OUT_DIR="${OUT_DIR:-$BUILD_DIR/dist}"
EXE="$BUILD_DIR/src/mednafen.exe"

if [ ! -f "$EXE" ]; then
	echo "Error: $EXE not found; run build-msys2.sh first." >&2
	exit 1
fi

VERSION="${1:-$(head -n 1 "$SRC_DIR/Documentation/modules.def" | tr -d '\r')}"
NAME="mednafen-$VERSION-win64"
STAGE_ROOT="$OUT_DIR/stage"
STAGE="$STAGE_ROOT/$NAME"
ZIP="$OUT_DIR/$NAME.zip"

rm -rf "$STAGE_ROOT"
mkdir -p "$STAGE/Documentation"

# The executable, stripped. A copy is stripped, so the build tree is untouched.
cp "$EXE" "$STAGE/mednafen.exe"
strip "$STAGE/mednafen.exe"

# The MINGW64 DLLs it loads, and the ones those load in turn. DLLs that are
# part of Windows (System32) are not copied.
COPIED=" "
copy_deps() {
	local file="$1" dll
	for dll in $(objdump -p "$file" | sed -n 's/^[[:space:]]*DLL Name: //p'); do
		case "$COPIED" in *" $dll "*) continue ;; esac
		COPIED="$COPIED$dll "
		if [ -f "/mingw64/bin/$dll" ]; then
			cp "/mingw64/bin/$dll" "$STAGE/"
			copy_deps "/mingw64/bin/$dll"
		elif [ ! -f "/c/Windows/System32/$dll" ]; then
			echo "Warning: $dll is in neither /mingw64/bin nor System32" >&2
		fi
	done
}
copy_deps "$STAGE/mednafen.exe"

# Documentation, as the earlier packager included it.
cp "$SRC_DIR/COPYING" "$SRC_DIR/ChangeLog" "$SRC_DIR/README" "$STAGE/"
cp "$SRC_DIR"/Documentation/*.html "$SRC_DIR"/Documentation/*.css \
	"$SRC_DIR"/Documentation/*.png "$SRC_DIR"/Documentation/*.txt \
	"$STAGE/Documentation/"

# Windows' own tar writes zip archives (bsdtar; -a picks the format from the
# file name). GNU tar in MSYS2 cannot.
TAR=/c/Windows/System32/tar.exe
rm -f "$ZIP"
"$TAR" -a -c -f "$(cygpath -w "$ZIP")" -C "$(cygpath -w "$STAGE_ROOT")" "$NAME"
rm -rf "$STAGE_ROOT"

echo "Entries in $(basename "$ZIP"): $("$TAR" -tf "$(cygpath -w "$ZIP")" | wc -l)"
(cd "$OUT_DIR" && sha256sum "$NAME.zip" > SHA256SUMS)
echo "Wrote $ZIP"
cat "$OUT_DIR/SHA256SUMS"
