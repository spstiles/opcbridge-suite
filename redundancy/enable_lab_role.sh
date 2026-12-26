#!/usr/bin/env bash
set -euo pipefail

usage() {
  echo 'Usage: sudo ./redundancy/enable_lab_role.sh MEMBER_DIRECTORY SHARED_IPV4 INTERFACE [--shared-sessions]'
  echo '       sudo ./redundancy/enable_lab_role.sh --shared-sessions'
  echo 'The second form reuses the existing lab role settings on this VM.'
}

case "${1:-}" in
  -h|--help) usage; exit 0;;
esac
if [[ $EUID -ne 0 ]]; then
  usage >&2
  exit 2
fi

role_config=/etc/opcbridge-quorum/role.env
sessions_unit=opcbridge-redundancy-sessions.service
sessions_dropin=/etc/systemd/system/opcbridge.service.d/31-redundancy-sessions.conf

validate_shared_ip() {
  local shared_ip="$1" a b c d octet
  if [[ ! "$shared_ip" =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}$ ]]; then
    echo 'Invalid shared IPv4 address.' >&2
    exit 1
  fi
  IFS=. read -r a b c d <<<"$shared_ip"
  for octet in "$a" "$b" "$c" "$d"; do
    if (( 10#$octet > 255 )); then
      echo 'Invalid shared IPv4 address.' >&2
      exit 1
    fi
  done
  if (( 10#$a == 0 || 10#$a == 127 || 10#$a >= 224 )); then
    echo 'The shared IP must be a unicast network address.' >&2
    exit 1
  fi
}

require_sessions_service() {
  if ! systemctl cat "$sessions_unit" >/dev/null; then
    echo 'Install the updated OPCBridge component before enabling shared sessions.' >&2
    exit 1
  fi
}

write_sessions_dropin() {
  local shared_ip="$1"
  install -d /etc/systemd/system/opcbridge.service.d
  cat > "$sessions_dropin" <<UNIT
[Unit]
Wants=opcbridge-redundancy-sessions.service
After=opcbridge-redundancy-sessions.service
[Service]
Environment=OPCBRIDGE_SHARED_SESSION_HOST=$shared_ip
Environment=OPCBRIDGE_SHARED_SESSION_SOCKET=/run/opcbridge-redundancy-sessions/session.sock
UNIT
}

start_sessions_service() {
  systemctl enable "$sessions_unit"
  systemctl restart "$sessions_unit"
}

if [[ $# -eq 1 && "$1" == --shared-sessions ]]; then
  if [[ ! -r "$role_config" ]]; then
    echo 'Set up the lab role on this VM before enabling shared sessions.' >&2
    exit 1
  fi
  shared_ip="$(sed -n 's/^OPCBRIDGE_SHARED_IP=//p' "$role_config")"
  validate_shared_ip "$shared_ip"
  require_sessions_service
  umask 077
  write_sessions_dropin "$shared_ip"
  systemctl daemon-reload
  start_sessions_service
  systemctl restart opcbridge.service
  echo 'Shared sessions enabled for this VM.'
  exit 0
fi

if [[ ( $# -ne 3 && $# -ne 4 ) || ( $# -eq 4 && "${4:-}" != --shared-sessions ) ]]; then
  usage >&2
  exit 2
fi

member_dir="$(realpath -e -- "$1")"
shared_ip="$2"
interface="$3"
if [[ "$member_dir" =~ [[:cntrl:]] ]]; then
  echo 'The member directory cannot contain control characters.' >&2
  exit 1
fi
for file in etcd.json ca.crt member.crt member.key; do
  if [[ ! -f "$member_dir/$file" ]]; then
    echo "Missing member bundle file $member_dir/$file" >&2
    exit 1
  fi
done
validate_shared_ip "$shared_ip"
if [[ ! "$interface" =~ ^[a-zA-Z0-9_.-]+$ || "$interface" == "." || "$interface" == ".." || "$interface" == "lo" ||
      ! -d "/sys/class/net/$interface" ]]; then
  echo 'Supply a connected interface on this VM.' >&2
  exit 1
fi

for command in etcdctl ip arping flock; do
  if ! command -v "$command" >/dev/null; then
    echo "Missing $command. Check etcd-client, iproute2, iputils-arping and util-linux." >&2
    exit 1
  fi
done
unit=opcbridge-redundancy-role.service
shared_sessions=0
if [[ "${4:-}" == --shared-sessions || -f "$sessions_dropin" ]]; then
  shared_sessions=1
fi
if ! systemctl cat "$unit" >/dev/null; then
  echo 'Install the updated OPCBridge component before enabling the lab role.' >&2
  exit 1
fi
if [[ "$shared_sessions" -eq 1 ]]; then
  require_sessions_service
fi
systemctl stop "$unit"
if ! flock -n /run/opcbridge-io-grant.lock true; then
  echo 'A lab role process still holds the grant lock. Stop simulate-role first.' >&2
  exit 1
fi

# Keep the bridge fail-closed if the role service is unavailable or stopped.
umask 077
install -d /etc/systemd/system/opcbridge.service.d
cat > /etc/systemd/system/opcbridge.service.d/30-redundancy-lab.conf <<'UNIT'
[Service]
Environment=OPCBRIDGE_REDUNDANCY_AUTHORITY_FILE=/run/opcbridge-io-grant
UNIT
install -d /etc/opcbridge-quorum
role_env="$(mktemp /etc/opcbridge-quorum/.role.env.XXXXXX)"
trap 'rm -f -- "$role_env"' EXIT
member_dir="${member_dir//\\/\\\\}"
member_dir="${member_dir//\"/\\\"}"
printf 'OPCBRIDGE_MEMBER_DIR="%s"\nOPCBRIDGE_SHARED_IP=%s\nOPCBRIDGE_SHARED_INTERFACE=%s\n' \
  "$member_dir" "$shared_ip" "$interface" > "$role_env"
mv -fT "$role_env" "$role_config"
if [[ "$shared_sessions" -eq 1 ]]; then
  write_sessions_dropin "$shared_ip"
fi
systemctl daemon-reload
if [[ "$shared_sessions" -eq 1 ]]; then
  start_sessions_service
fi
systemctl restart opcbridge.service
systemctl enable --now "$unit"
echo "Follow role changes with sudo journalctl -fu $unit"
