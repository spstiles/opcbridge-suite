#!/usr/bin/env bash
set -euo pipefail
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/opcbridge-flow-execution.XXXXXX")"
trap 'rm -rf -- "$build_dir"' EXIT
if [[ $# -gt 1 ]]; then echo 'Usage: run-execution-tests.sh [path-to-mosquitto-broker]' >&2; exit 2; fi
if [[ $# -eq 1 && ! -x "$1" ]]; then echo 'Supply an executable mosquitto broker path.' >&2; exit 2; fi
"${CXX:-g++}" -std=c++17 -O1 -Wall -Wextra -Werror -pthread -I"$repo_root/opcbridge" \
  "$repo_root/tests/flow/execution_authority_test.cpp" -lcurl -lmosquitto -lcrypto -o "$build_dir/flow-execution"
"$build_dir/flow-execution" "$@"
