#!/usr/bin/env bash
set -euo pipefail
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
test_build="$(mktemp -d "${TMPDIR:-/tmp}/opcbridge-redundancy-native.XXXXXX")"
trap 'rm -rf -- "$test_build"' EXIT
read -r -a openssl_flags <<<"$(pkg-config --cflags --libs openssl)"
for name in hmi_sync switchover workspace_plan control_config control_scope control_edit control_references control_install control_quorum control_runtime enrollment enrollment_service setup_coordinator replacement replacement_execution replacement_hmi replacement_admission peer_service witness_replacement install; do
  "${CXX:-g++}" -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror \
    "$repo_root/tests/redundancy/${name}_native_test.cpp" \
    -pthread "${openssl_flags[@]}" -o "$test_build/$name"
  if [[ "$name" == install ]]; then "$test_build/$name" "$repo_root"; else "$test_build/$name"; fi
done
for name in runtime_config_state workspace_prepare workspace_prepared_store workspace_replacement identity_recovery redundancy_io_authority redundancy_execution_detection control_execution_gate; do
  "${CXX:-g++}" -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror \
    "$repo_root/opcbridge/test_${name}.cpp" -pthread "${openssl_flags[@]}" -o "$test_build/$name"
  "$test_build/$name"
done
