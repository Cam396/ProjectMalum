#!/bin/bash
# SPDX-License-Identifier: MIT
# Run after building the experimental 4.2 plug-in.
set -euo pipefail
cd "$(dirname "$0")/.."
export MALUM_V3D_VERSION=42
ROOT="$PWD/drivers/v3d71/metal"
OUT="$PWD/build/graphics/out"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
source "$ROOT/flags.sh"
read -ra libs < "$OUT/mesa.libs"
xcrun clang -std=c11 -O2 -Wall -Werror -fsanitize=undefined,address -I"$ROOT" -DV3D_VERSION=42 \
    tests/graphics/test_probe.c -o build/probe42
build/probe42
xcrun clang $CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=all tests/graphics/test_v3d42_cl.c \
    -o build/test_v3d42_cl "$OUT/lib/libmfv3d.a" "$OUT/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit
build/test_v3d42_cl
