# Shared by the suite installer and the witness-only installer.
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
