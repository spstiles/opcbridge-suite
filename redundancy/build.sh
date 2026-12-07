#!/usr/bin/env bash
set -euo pipefail
root_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
output="${1:-$root_dir/build/opcbridge-redundancy-role}"
mkdir -p "$(dirname "$output")"
"${CXX:-g++}" -std=c++17 -O2 -Wall -Wextra -Wpedantic \
  "$root_dir/redundancy/role.cpp" -o "$output" \
  -pthread $(pkg-config --cflags --libs openssl)
