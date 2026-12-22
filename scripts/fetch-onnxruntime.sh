#!/usr/bin/env bash
# Provision the ONNX Runtime C++ package used by crossfade-align.
#
#   fetch-onnxruntime.sh [dest-dir]
#
# Downloads a pinned official ONNX Runtime release, verifies its SHA-256 and
# lays out <dest>/include + <dest>/lib so CMake can auto-detect it. Re-running
# is a no-op once the headers + library are present. Offline installs can set
# P100_ONNXRUNTIME_ARCHIVE to a pre-downloaded .tgz/.zip (or place it at
# <dest>/onnxruntime-archive.tgz).
set -euo pipefail

DEST="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/build/onnxruntime}"
VERSION="${P100_ONNXRUNTIME_VERSION:-1.20.1}"
BASE="${P100_ONNXRUNTIME_BASE_URL:-https://github.com/microsoft/onnxruntime/releases/download/v$VERSION}"

if [ -f "$DEST/include/onnxruntime_cxx_api.h" ] && \
   ls "$DEST"/lib/libonnxruntime.so* >/dev/null 2>&1; then
    exit 0
fi

case "$(uname -s)" in
    Linux) os=linux ;;
    *)
        echo "fetch-onnxruntime: unsupported OS $(uname -s); install ONNX Runtime manually and set ONNXRUNTIME_ROOT" >&2
        exit 1
        ;;
esac
case "$(uname -m)" in
    x86_64|amd64) arch=x64 ;;
    *) echo "fetch-onnxruntime: unsupported architecture $(uname -m)" >&2; exit 1 ;;
esac

# SHA-256 of onnxruntime-$os-$arch-$VERSION.tgz for the pinned x64 release.
sha256=""
if [ "$VERSION" = "1.20.1" ] && [ "$os" = "linux" ] && [ "$arch" = "x64" ]; then
    sha256="67db4dc1561f1e3fd42e619575c82c601ef89849afc7ea85a003abbac1a1a105"
fi

mkdir -p "$DEST"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/crossfade-ort.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

ARCHIVE="${P100_ONNXRUNTIME_ARCHIVE:-}"
if [ -z "$ARCHIVE" ] && [ -f "$DEST/onnxruntime-archive.tgz" ]; then
    ARCHIVE="$DEST/onnxruntime-archive.tgz"
fi
if [ -z "$ARCHIVE" ]; then
    ARCHIVE="$TMP/onnxruntime.tgz"
    URL="$BASE/onnxruntime-$os-$arch-$VERSION.tgz"
    echo "fetch-onnxruntime: downloading ONNX Runtime $VERSION ($os-$arch) ..."
    if command -v curl >/dev/null 2>&1; then
        curl -fL --retry 3 --connect-timeout 20 -o "$ARCHIVE" "$URL"
    elif command -v wget >/dev/null 2>&1; then
        wget -q -O "$ARCHIVE" "$URL"
    else
        echo "fetch-onnxruntime: neither curl nor wget is available" >&2
        exit 1
    fi
fi

if [ -n "$sha256" ] && [ -n "${P100_ONNXRUNTIME_ARCHIVE:-}" ] && [ "$VERSION" != "1.20.1" ]; then
    sha256=""
fi
if [ -n "$sha256" ]; then
    if command -v sha256sum >/dev/null 2>&1; then
        actual="$(sha256sum "$ARCHIVE" | awk '{print $1}')"
    else
        actual="$(python3 - "$ARCHIVE" <<'EOF'
import hashlib, sys
h = hashlib.sha256()
with open(sys.argv[1], 'rb') as f:
    for chunk in iter(lambda: f.read(1 << 20), b''):
        h.update(chunk)
print(h.hexdigest())
EOF
)"
    fi
    if [ "$actual" != "$sha256" ]; then
        echo "fetch-onnxruntime: checksum mismatch for $ARCHIVE" >&2
        exit 1
    fi
fi

tar -xzf "$ARCHIVE" -C "$TMP"
SRC="$(find "$TMP" -maxdepth 2 -type d -name 'onnxruntime-*' | head -n1)"
if [ -z "$SRC" ] || [ ! -d "$SRC/include" ] || [ ! -d "$SRC/lib" ]; then
    echo "fetch-onnxruntime: archive layout was not recognized" >&2
    exit 1
fi
rm -rf "$DEST/include" "$DEST/lib"
cp -a "$SRC/include" "$DEST/"
cp -a "$SRC/lib" "$DEST/"
echo "fetch-onnxruntime: installed ONNX Runtime $VERSION at $DEST"
