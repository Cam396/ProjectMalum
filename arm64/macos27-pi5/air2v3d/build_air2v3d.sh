#!/usr/bin/env bash
set -euo pipefail

SCR="/mnt/c/Users/Whoever/.gemini/antigravity/brain/13af5d95-bcba-4773-b38b-4416877ba545/scratch"
DST="/mnt/build/ravynOS/arm64/macos27-pi5/air2v3d"
BUILD="/home/cam/air2v3d-build"

mkdir -p "$DST/include/air2v3d" "$DST/src" "$DST/tests"
cp "$SCR/air2v3d_cmake.txt"     "$DST/CMakeLists.txt"
cp "$SCR/air2v3d_h.txt"         "$DST/include/air2v3d/air2v3d.h"
cp "$SCR/air_module_hpp.txt"    "$DST/src/air_module.hpp"
cp "$SCR/air_module_cpp.txt"    "$DST/src/air_module.cpp"
cp "$SCR/air_to_nir_hpp.txt"    "$DST/src/air_to_nir.hpp"
cp "$SCR/air_to_nir_cpp.txt"    "$DST/src/air_to_nir.cpp"
cp "$SCR/v3d_backend_hpp.txt"   "$DST/src/v3d_backend.hpp"
cp "$SCR/v3d_backend_cpp.txt"   "$DST/src/v3d_backend.cpp"
cp "$SCR/air2v3d_api_cpp.txt"   "$DST/src/air2v3d_api.cpp"
cp "$SCR/air2v3d_main_cpp.txt"  "$DST/src/main.cpp"
cp "$SCR/test_air2v3d_cpp.txt"  "$DST/tests/test_air2v3d.cpp"

cmake -S "$DST" -B "$BUILD" -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
ninja -C "$BUILD" -j"$(nproc)"
"$BUILD/test_air2v3d"
