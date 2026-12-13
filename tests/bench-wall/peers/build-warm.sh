#!/usr/bin/env bash
# Invoke in the checkout matching the runtime; C++ RunLimits is not a fixed ABI.
set -euo pipefail
out=$(realpath "$1")
runtime=$(realpath "$2")
cd "$(dirname "$0")"
libs=("$runtime"/lib/neura/libneura-core-*.so)
[[ ${#libs[@]} -eq 1 && -f ${libs[0]} ]] || { echo 'Expected one runtime core library' >&2; exit 1; }
"${CXX:-c++}" -O3 -DNDEBUG -std=c++20 -I../../../src ../warm-neura.cpp "${libs[0]}" \
    -Wl,-rpath,"$runtime/lib/neura" -o "$out/warm-neura"
