#!/usr/bin/env bash
set -euo pipefail

usage() {
  echo 'Usage: sudo ./install_witness.sh'
  echo 'Installs the Linux OPCBridge witness unit and its quorum dependency. Requires systemd.'
}

case "${1:-}" in
  -h|--help) usage; exit 0;;
esac
if [[ $# -ne 0 ]]; then
  usage >&2
  exit 2
fi
if [[ $EUID -ne 0 ]]; then
  echo 'Run the witness installer with sudo.' >&2
  exit 1
fi
if ! command -v systemctl >/dev/null; then
  echo 'The witness installer requires systemd.' >&2
  exit 1
fi
root_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$root_dir/redundancy/install-quorum-unit.sh"
install_witness_packages() {
  export DEBIAN_FRONTEND=noninteractive
  apt-get update && apt-get install -y --no-install-recommends "$@"
}
# The witness builds the same native support executable as an OPCBridge peer.
# Build dependencies are needed only for this source installation, not for runtime interpretation.
native_build_packages=()
command -v g++ >/dev/null || native_build_packages+=(g++)
command -v pkg-config >/dev/null || native_build_packages+=(pkg-config)
[[ -f /usr/include/nlohmann/json.hpp ]] || native_build_packages+=(nlohmann-json3-dev)
if ! command -v pkg-config >/dev/null || ! pkg-config --exists openssl; then native_build_packages+=(libssl-dev); fi
if [[ ${#native_build_packages[@]} -gt 0 ]]; then install_witness_packages "${native_build_packages[@]}"; fi
"$root_dir/redundancy/build-services.sh"
install -d -m 0755 /opt/opcbridge-suite/bin
install -m 0755 "$root_dir/build/opcbridge-redundancy-services" /opt/opcbridge-suite/bin/opcbridge-redundancy-services
install_quorum_dependencies witness install_witness_packages
install_quorum_unit witness "$root_dir/redundancy"
install_enrollment_service witness /opt/opcbridge-suite opcbridge-quorum
systemctl daemon-reload
echo 'Installed opcbridge-quorum@witness.service.'
echo 'Witness enrollment listens on TCP 2383.'
echo 'Witness ready for enrollment from SCADA.'
