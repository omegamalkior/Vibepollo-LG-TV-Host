#!/bin/sh
# Vibepollo host for rooted LG webOS TVs. Must run as root.
#   vibepollo.sh setup   - register the capture helper on the luna bus and create config
#   vibepollo.sh start   - setup + start the server as a systemd transient unit, then arm autostart
#   vibepollo.sh stop    - stop only the verified Vibepollo service group
#   vibepollo.sh status  - show state
#   vibepollo.sh remove  - stop and remove the boot hook + luna registration (keeps config)
APP=${VP_APP:-/media/developer/apps/usr/palm/applications/com.omegamalkior.vibepollo}
DATA=${VP_DATA:-/media/developer/vibepollo}
LS2=${VP_LS2:-/var/luna-service2-dev}
ID=com.omegamalkior.vibepollo.vpcap
INITD=${VP_INITD:-/var/lib/webosbrew/init.d}
HOOK=${VP_HOOK:-$INITD/60-vibepollo}
UNIT=${VP_UNIT:-vibepollo}
SETTLE_TICKS=${VP_SETTLE_TICKS:-4}

setup() {
  chmod +x "$APP/bin/vibepollo" "$APP/bin/vpcap" "$APP/lib/ld-linux-aarch64.so.1" "$APP/vibepollo.sh" 2>/dev/null || return 1
  # libvtcapture registers on the luna bus; without this role it aborts.
  mkdir -p "$LS2/roles.d" "$LS2/manifests.d" "$LS2/client-permissions.d" || return 1
  cat > "$LS2/roles.d/$ID.role.json" <<JSON || return 1
{"exeName":"$APP/bin/vpcap","type":"regular","allowedNames":["com.omegamalkior.vibepollo*","com.webos.service.capture.client*","com.webos.rm.client.*"],"permissions":[{"service":"com.omegamalkior.vibepollo*","outbound":["*"]},{"service":"com.webos.service.capture.client*","outbound":["*"]},{"service":"com.webos.rm.client.*","outbound":["com.webos.media"]}]}
JSON
  cat > "$LS2/client-permissions.d/$ID.perm.json" <<JSON || return 1
{"com.omegamalkior.vibepollo*":["all"],"com.webos.service.capture.client*":["all"],"com.webos.rm.client.*":["all"]}
JSON
  cat > "$LS2/manifests.d/$ID.json" <<JSON || return 1
{"id":"$ID","version":"1.0.0","roleFiles":["$LS2/roles.d/$ID.role.json"],"clientPermissionFiles":["$LS2/client-permissions.d/$ID.perm.json"]}
JSON
  ls-control scan-services >/dev/null 2>&1 || return 1

  mkdir -p "$DATA" || return 1
  if [ ! -f "$DATA/sunshine.conf" ]; then
    cat > "$DATA/sunshine.conf" <<CONF || return 1
sunshine_name = LG webOS TV
min_log_level = info
log_path = $DATA/sunshine.log
file_apps = $DATA/apps.json
credentials_file = $DATA/credentials.json
file_state = $DATA/state.json
vibeshine_file_state = $DATA/vibeshine_state.json
pkey = $DATA/pkey.pem
cert = $DATA/cert.pem
origin_web_ui_allowed = lan
upnp = disabled
# Input injection (uinput) is off by default: it can wake the panel and is untested on webOS.
keyboard = disabled
mouse = disabled
controller = disabled
CONF
  fi
  [ -f "$DATA/apps.json" ] || echo '{"apps":[{"name":"TV","image-path":"desktop.png"}]}' > "$DATA/apps.json"
}

# Never signal helpers by name. systemd owns the whole service cgroup.
# Refuse service changes if the state, executable or ownership is ambiguous.
snapshot() {
  load= state= pid= mode= command_line= restarts=
  reply=$(systemctl show "$UNIT" -p LoadState -p ActiveState -p MainPID \
    -p KillMode -p ExecStart -p NRestarts 2>/dev/null)
  rc=$?
  while IFS='=' read -r key value; do
    case "$key" in
      LoadState) load=$value ;;
      ActiveState) state=$value ;;
      MainPID) pid=$value ;;
      KillMode) mode=$value ;;
      ExecStart) command_line=$value ;;
      NRestarts) restarts=$value ;;
    esac
  done <<PROPS
$reply
PROPS
  case "$pid" in ''|*[!0-9]*) return 1 ;; esac
  case "$load:$state:$pid" in
    not-found:inactive:0) return 0 ;;
    loaded:*:*) [ "$rc" = 0 ] && [ -n "$state" ] ;;
    *) return 1 ;;
  esac
}

owned() {
  [ "$mode" = control-group ] || return 1
  case "$command_line" in
    *"path=$APP/bin/vibepollo ;"*"argv[]=$APP/bin/vibepollo $DATA/sunshine.conf ;"*) return 0 ;;
    *) return 1 ;;
  esac
}

stopped() {
  [ "$state" = inactive ] && [ "$pid" = 0 ] || return 1
  pidof vibepollo >/dev/null 2>&1
  [ "$?" = 1 ]
}

current() {
  [ "$state" = active ] && [ "$pid" -gt 1 ] && owned || return 1
  # A previous in-memory build may have the same path after an atomic upgrade.
  # Compare device and inode, not the process title or package metadata.
  live=$(stat -Lc '%d:%i' "/proc/$pid/exe" 2>/dev/null) || return 1
  disk=$(stat -Lc '%d:%i' "$APP/bin/vibepollo" 2>/dev/null) || return 1
  [ -n "$live" ] && [ "$live" = "$disk" ]
}

stop_host() {
  snapshot || { echo "Cannot check the host. Nothing removed."; return 1; }
  if [ "$state" != inactive ] || [ "$pid" != 0 ]; then
    owned || { echo "Cannot confirm service ownership. Nothing stopped."; return 1; }
    systemctl stop "$UNIT" 2>/dev/null || {
      echo "Stop failed. Startup settings and registration kept."
      return 1
    }
    snapshot || { echo "Cannot confirm stop. Startup settings kept."; return 1; }
  fi
  stopped || { echo "Host may still be running. Startup settings kept."; return 1; }
}

# The configured HTTP port defaults to 47989. Require the exact PID to own
# this listener and answer serverinfo. Do not trust an older local server.
ready() {
  port=$(awk -F= '
    BEGIN { p=47989 }
    /^[[:space:]]*port[[:space:]]*=/ {
      p=$2; sub(/#.*/, "", p); gsub(/[[:space:]]/, "", p)
    }
    END { if (p !~ /^[0-9]+$/ || p<1 || p+0>65535) exit 1; print p+0 }
  ' "$DATA/sunshine.conf") || return 1
  hex=$(printf '%04X' "$port") || return 1
  sockets=$(ls -l "/proc/$pid/fd" 2>/dev/null) || return 1
  inode_ok=no
  for table in "/proc/$pid/net/tcp" "/proc/$pid/net/tcp6"; do
    [ -r "$table" ] || continue
    for inode in $(awk -v port="$hex" '$4=="0A" && $2 ~ (":" port "$") && $10~/^[1-9][0-9]*$/ {print $10}' "$table"); do
      case "$sockets" in *"socket:[$inode]"*) inode_ok=yes; break 2 ;; esac
    done
  done
  [ "$inode_ok" = yes ] || return 1
  info=$(curl -q --noproxy '*' -fsS --max-time 1 "http://127.0.0.1:$port/serverinfo" 2>/dev/null) || return 1
  case "$info" in *'status_code="200"'*'<appversion>'*'</appversion>'*) return 0 ;; *) return 1 ;; esac
}

install_hook() (
  [ -d "$INITD" ] || { echo "Startup folder is unavailable."; exit 1; }
  if [ -L "$HOOK" ] || { [ -e "$HOOK" ] && ! grep -Fq "$APP/vibepollo.sh start" "$HOOK"; }; then
    echo "Unrecognized startup entry. Kept it unchanged."
    exit 1
  fi
  hook_tmp=$(mktemp "$INITD/.vibepollo.XXXXXX") || exit 1
  trap 'rm -f "$hook_tmp"' EXIT
  cat > "$hook_tmp" <<HOOKEOF || exit 1
#!/bin/sh
# Vibepollo (Moonlight host) autostart. Remove with: $APP/vibepollo.sh remove
[ -x $APP/vibepollo.sh ] && $APP/vibepollo.sh start >/dev/null 2>&1 &
HOOKEOF
  chmod 755 "$hook_tmp" && mv -f "$hook_tmp" "$HOOK"
)

failed_start() {
  echo "$1 Startup entry unchanged."
  # Only withdraw a launch made by this invocation. Do not stop a previous host.
  if [ "$started" = yes ]; then
    stop_host || echo "Check host status before retrying."
  fi
  return 1
}

start_host() {
  snapshot || { echo "Cannot read host state. Start cancelled."; return 1; }
  started=no
  if [ "$state" = active ]; then
    current || { echo "Another or older host is running. Stop it before starting this build."; return 1; }
  else
    stopped || { echo "Host not fully stopped. Check status before starting."; return 1; }
    setup || { echo "Host setup failed."; return 1; }
    if ! systemd-run --unit="$UNIT" --collect \
      -p Restart=always -p RestartSec=5 -p StartLimitIntervalSec=120 -p StartLimitBurst=5 \
      -p LimitCORE=0 -p KillMode=control-group -p TimeoutStopSec=4 -p WorkingDirectory="$APP" \
      "$APP/bin/vibepollo" "$DATA/sunshine.conf" >>"$DATA/start.log" 2>&1; then
      echo "Host launch failed. Startup entry unchanged."
      return 1
    fi
    started=yes
  fi
  first=
  i=0
  while [ "$i" -lt "$SETTLE_TICKS" ]; do
    sleep 0.5
    if ! snapshot || ! current || { [ -n "$first" ] && [ "$pid" != "$first" ]; } ||
       { [ "$started" = yes ] && [ "$restarts" != 0 ]; }; then
      failed_start "Host exited or restarted during startup."
      return 1
    fi
    first=$pid
    i=$((i + 1))
  done
  if ! ready || ! snapshot || ! current || [ "$first" != "$pid" ]; then
    failed_start "The installed host did not confirm readiness."
    return 1
  fi
  install_hook || { failed_start "Could not enable automatic startup."; return 1; }
  echo "Host ready. Automatic startup enabled."
}

show_status() {
  snapshot || { echo "Host state unknown. Refresh status to retry."; return 1; }
  if current; then
    if ready; then echo "Installed host is running and ready."
    else echo "Host running. Readiness not confirmed."; fi
  elif stopped; then echo "Host stopped."
  elif [ "$state" = active ]; then echo "An older or different host is running."
  else echo "Host state: $state"; fi
  if [ -x "$HOOK" ]; then echo "Automatic startup enabled."; else echo "Automatic startup disabled."; fi
  grep -E '^[[:space:]]*(mouse|controller)[[:space:]]*=' "$DATA/sunshine.conf" 2>/dev/null || :
}

# Explicit opt-in for paired clients. Never restart or change a running session.
controls() (
  config="$DATA/sunshine.conf"
  snapshot && stopped || { echo "Confirm the host has stopped before changing controls."; exit 1; }
  if [ ! -f "$config" ] || [ -L "$config" ]; then
    echo "Start and stop the host once to create its settings."; exit 1
  fi
  mode=disabled
  if [ "$1" = controls ]; then
    if [ ! -c /dev/uinput ] || [ ! -w /dev/uinput ]; then
      echo "Virtual input is unavailable. Settings unchanged."; exit 1
    fi
    mode=enabled
  fi
  umask 077
  tmp=$(mktemp "$DATA/.controls.XXXXXX") || exit 1
  trap 'rm -f "$tmp"' EXIT
  # Keep all unrelated options, including audio and pairing settings.
  awk -v mode="$mode" '
    /^[[:space:]]*(mouse|controller|keyboard)[[:space:]]*=/ { next }
    mode == "enabled" && /^[[:space:]]*gamepad[[:space:]]*=/ { next }
    { print }
    END {
      print "keyboard = disabled"
      print "mouse = " mode
      print "controller = " mode
      if (mode == "enabled") print "gamepad = xone"
    }' "$config" > "$tmp" || exit 1
  mv -f "$tmp" "$config" || exit 1
  echo "Mouse and controller $mode. Start the host to apply."
)

# Serialize changes across the TV panel, boot hook and any delayed replies.
# Status stays read-only. flock automatically releases on process exit.
case "$1" in
  status) show_status; exit $? ;;
  controls|viewonly|setup|start|stop|remove|creds) ;;
  *) echo "usage: $0 setup|start|stop|status|controls|viewonly|remove|creds <user> <pass>"; exit 1 ;;
esac
mkdir -p "$DATA" || exit 1
if command -v flock >/dev/null 2>&1; then
  exec 9<"$DATA" || exit 1
  flock -n 9 || { echo "A host command is already running. Refresh status."; exit 1; }
else
  # Some TV images omit flock. Lock only in volatile storage.
  lock="/tmp/$UNIT.vibepollo.lock"
  mkdir "$lock" 2>/dev/null || { echo "Host command lock busy. Refresh status."; exit 1; }
  trap 'rmdir "$lock" 2>/dev/null || :' EXIT
fi

case "$1" in
  controls|viewonly) controls "$1" ;;
  setup) setup ;;
  start) start_host ;;
  stop)
    stop_host || exit 1
    echo "Host stopped. Automatic startup unchanged."
    ;;
  remove)
    if [ -L "$HOOK" ] || { [ -e "$HOOK" ] && ! grep -Fq "$APP/vibepollo.sh start" "$HOOK"; }; then
      echo "Unrecognized startup entry. Nothing removed."
      exit 1
    fi
    stop_host || exit 1
    rm -f "$HOOK" "$LS2/roles.d/$ID.role.json" "$LS2/client-permissions.d/$ID.perm.json" "$LS2/manifests.d/$ID.json" ||
      { echo "Could not remove all startup files. Check status."; exit 1; }
    ls-control scan-services >/dev/null 2>&1 || { echo "Startup disabled. Service refresh failed."; exit 1; }
    echo "Host stopped. Automatic startup removed. Settings kept."
    ;;
  creds) "$APP/bin/vibepollo" "$DATA/sunshine.conf" --creds "$2" "$3" 2>&1 | tail -n 1 ;;
esac
