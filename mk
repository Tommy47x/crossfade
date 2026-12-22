#!/bin/bash
set -e
cd "$(dirname "$0")" || exit
#rm -rf build
mkdir -p build
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts/fetch-onnxruntime.ps1 -Dest build/onnxruntime || true
        ;;
    *)
        bash scripts/fetch-onnxruntime.sh build/onnxruntime || true
        ;;
esac
cd build || exit
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j"$(nproc)"
exec ./crossfade
