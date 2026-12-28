# Shared by the suite installer and the witness-only installer.
install_quorum_dependencies() {
  local instance="$1" install_packages="$2" pair command package state
  local -a packages=()
  local masked_here=0 result=0

  if ! PATH=/usr/local/bin:/usr/sbin:/usr/bin:/bin command -v etcd >/dev/null; then
    packages+=(etcd-server)
  fi
  local tools="etcdctl:etcd-client python3:python3 openssl:openssl"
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
  local instance="$1" source_dir="$2" prefix="$3" group="$4"
  local start_service="${5:-1}" enable_service="${6:-1}"
  install -d -m 0755 "$prefix/lib/redundancy"
  install -m 0644 "$source_dir/enrollment.py" "$source_dir/activation.py" "$source_dir/accounts.py" "$source_dir/lab.py" \
    "$source_dir/screen_sync.py" "$source_dir/workspace_plan.py" "$source_dir/shared_ip.py" \
    "$source_dir/io_grant.py" "$prefix/lib/redundancy/"
  install -m 0755 "$source_dir/enable_lab_role.sh" "$prefix/lib/redundancy/"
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
ExecStart=/usr/bin/python3 "$prefix/lib/redundancy/enrollment.py" --instance $instance --group $group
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
ExecStart=/usr/bin/python3 "$prefix/lib/redundancy/lab.py" sync-screens /etc/opcbridge-quorum/peer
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
