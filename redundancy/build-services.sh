#!/usr/bin/env bash
set -euo pipefail
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
output="${1:-$repo_root/build/opcbridge-redundancy-services}"
mkdir -p "$(dirname "$output")"
read -r -a openssl_flags <<<"$(pkg-config --cflags --libs openssl)"
"${CXX:-g++}" -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror \
  "$repo_root/redundancy/services.cpp" -o "$output" -pthread "${openssl_flags[@]}"
