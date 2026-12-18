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
install_quorum_dependencies witness install_witness_packages
install_quorum_unit witness "$root_dir/redundancy"
install_enrollment_service witness "$root_dir/redundancy" /opt/opcbridge-suite opcbridge-quorum
systemctl daemon-reload
echo 'Installed opcbridge-quorum@witness.service.'
echo 'Witness enrollment listens on TCP 2383.'
for attempt in {1..20}; do
  if [[ -f /etc/opcbridge-quorum/enrollment/token ]]; then break; fi
  sleep 1
done
echo 'Copy this witness pairing code into SCADA:'
python3 /opt/opcbridge-suite/lib/redundancy/enrollment.py --instance witness --show-code
