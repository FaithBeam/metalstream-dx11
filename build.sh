#!/bin/sh
# Builds sl.interposer.dll and the two test programs into build/ with MinGW-w64.
set -e
cd "$(dirname "$0")"
VERSION=${VERSION:-0.1.0}
CXX=${CXX:-x86_64-w64-mingw32-g++}
FLAGS="-std=c++17 -O2 -static -Ithird_party/streamline -Ithird_party/nvngx -DWIN32_LEAN_AND_MEAN -DNOMINMAX"
mkdir -p build
$CXX $FLAGS -shared -static-libgcc -static-libstdc++ -s -DMETALSTREAM_DX11_VERSION="\"$VERSION\"" \
    -o build/sl.interposer.dll src/sl_interposer.cpp -ld3d11 -ldxguid
$CXX $FLAGS -o build/engine_sim.exe tests/engine_sim.cpp -ld3d11 -ldxguid
$CXX $FLAGS -o build/ngx_d3d11_probe.exe tests/ngx_d3d11_probe.cpp -ld3d11 -ldxguid
echo "Built build/sl.interposer.dll ($VERSION) and the tests."
