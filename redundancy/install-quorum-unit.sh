# Shared by the suite installer and the witness-only installer.
install_quorum_dependencies() {
  local instance="$1" install_packages="$2" pair command package state
  local -a packages=()
  local masked_here=0 result=0

  if ! PATH=/usr/local/bin:/usr/sbin:/usr/bin:/bin command -v etcd >/dev/null; then
    packages+=(etcd-server)
  fi
  local tools="etcdctl:etcd-client openssl:openssl"
  if [[ "$instance" == peer ]]; then tools+=" ip:iproute2 arping:iputils-arping"; fi
  for pair in $tools; do
    command="${pair%%:*}"
    package="${pair#*:}"
    if ! PATH=/usr/local/bin:/usr/sbin:/usr/bin:/bin command -v "$command" >/dev/null; then
      packages+=("$package")
    fi
  done
  if [[ "${#packages[@]}" -eq 0 ]]; then return 0; fi

  if ! command -v apt-get >/dev/null; then
    printf 'Could not install the quorum dependencies automatically: %s\n' "${packages[*]}" >&2
    return 1
  fi

  if [[ "${packages[0]}" == etcd-server ]]; then
    # The distribution service has standalone defaults. Keep it from starting
    # during package installation. OPCBridge starts its own enrolled unit.
    if systemctl is-active --quiet etcd.service; then
      echo 'An existing etcd service is active. Resolve its executable path before installing quorum dependencies.' >&2
      return 1
    fi
    state="$(systemctl is-enabled etcd.service 2>/dev/null || true)"
    case "$state" in
      masked|masked-runtime) ;;
      *)
        systemctl mask --runtime etcd.service || return 1
        masked_here=1
        ;;
    esac
  fi

  "$install_packages" "${packages[@]}" || result=$?
  if [[ "$masked_here" -eq 1 ]]; then
    # Leave existing administrator-managed enablement alone.
    if [[ -z "$state" || "$state" == not-found || "$state" == disabled ]]; then
      if PATH=/usr/local/bin:/usr/sbin:/usr/bin:/bin command -v etcd >/dev/null; then
        systemctl disable etcd.service || return 1
      fi
    fi
    systemctl unmask --runtime etcd.service || return 1
  fi
  return "$result"
}

install_enrollment_service() {
  local instance="$1" prefix="$2" group="$3"
  local start_service="${4:-1}" enable_service="${5:-1}"
  if [[ ! -x "$prefix/bin/opcbridge-redundancy-services" ]]; then
    echo 'The native redundancy services executable has not been installed.' >&2
    return 1
  fi
  cat > /etc/systemd/system/opcbridge-enrollment.service <<EOF
[Unit]
Description=OPCBridge redundancy enrollment
Wants=network-online.target
After=network-online.target

[Service]
Type=exec
Environment=PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
RuntimeDirectory=opcbridge-enrollment
RuntimeDirectoryMode=0755
ExecStart="$prefix/bin/opcbridge-redundancy-services" enrollment --instance $instance --group $group
Restart=on-failure
RestartSec=2
UMask=0077
NoNewPrivileges=true
PrivateTmp=true
ProtectSystem=full
ReadWritePaths=/etc/opcbridge-quorum /etc/systemd/system /run

[Install]
WantedBy=multi-user.target
EOF
  if [[ "$instance" == peer ]]; then
    cat > /etc/systemd/system/opcbridge-lab-screen-sync.service <<EOF
[Unit]
Description=OPCBridge redundant peer services
Wants=network-online.target opcbridge-quorum@peer.service
After=network-online.target opcbridge-quorum@peer.service opcbridge.service

[Service]
Type=exec
Environment=PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
ExecStart="$prefix/bin/opcbridge-redundancy-services" peer --directory /etc/opcbridge-quorum/peer
Restart=on-failure
RestartSec=3
UMask=0077

[Install]
WantedBy=multi-user.target
EOF
  fi
  systemctl daemon-reload
  if [[ "$enable_service" -eq 1 ]]; then systemctl enable opcbridge-enrollment.service; fi
  if [[ "$start_service" -eq 1 ]]; then systemctl restart opcbridge-enrollment.service; fi
  if [[ "$instance" == peer && -f /etc/opcbridge-quorum/peer/etcd.json ]]; then
    if [[ "$enable_service" -eq 1 ]]; then systemctl enable opcbridge-lab-screen-sync.service; fi
    if [[ "$start_service" -eq 1 ]]; then systemctl restart opcbridge-lab-screen-sync.service; fi
  fi
  # Remove only retired files installed by earlier redundancy versions; preserve user files and all configuration.
  local legacy_module
  for legacy_module in enrollment activation accounts lab screen_sync workspace_plan shared_ip io_grant; do
    rm -f -- "$prefix/lib/redundancy/$legacy_module.py"
    rm -f -- "$prefix/lib/redundancy/__pycache__/$legacy_module."*.pyc
  done
  rm -f -- "$prefix/lib/redundancy/enable_lab_role.sh"
  if [[ -d "$prefix/lib/redundancy/__pycache__" ]]; then rmdir -- "$prefix/lib/redundancy/__pycache__" 2>/dev/null || true; fi
  if [[ -d "$prefix/lib/redundancy" ]]; then rmdir -- "$prefix/lib/redundancy" 2>/dev/null || true; fi
}

install_quorum_unit() {
  local instance="$1"
  local source_dir="$2"
  local account="opcbridge-quorum"

  if ! getent passwd "$account" >/dev/null; then
    useradd --system --user-group --home-dir /nonexistent --no-create-home \
      --shell /usr/sbin/nologin "$account"
  fi

  install -d -o root -g "$account" -m 0750 "/etc/opcbridge-quorum/$instance"
  install -m 0644 "$source_dir/opcbridge-quorum@.service" \
    /etc/systemd/system/opcbridge-quorum@.service
}

restart_active_redundancy_runtime() {
  local start_services="${1:-1}"
  [[ "$start_services" -eq 1 && -f /etc/opcbridge-quorum/role.env ]] || return 0
  local unit
  # Both processes use the role executable. Replacing the file does not update
  # an already-running process; activate the new binary after the core restart.
  for unit in opcbridge-redundancy-sessions.service opcbridge-redundancy-role.service; do
    if systemctl is-active --quiet "$unit"; then
      echo "Restarting $unit to activate the installed redundancy update..."
      if ! systemctl restart "$unit"; then
        echo "Failed to restart $unit. Check its service log before requesting switchover." >&2
        return 1
      fi
    fi
  done
}
