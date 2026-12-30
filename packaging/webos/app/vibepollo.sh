#!/bin/sh
# Vibepollo host for rooted LG webOS TVs. Must run as root.
#   vibepollo.sh setup   - register the capture helper on the luna bus and create config
#   vibepollo.sh start   - setup + start the server as a systemd transient unit, then arm autostart
#   vibepollo.sh stop    - stop the server and reap any leftover helpers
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
  chmod +x "$APP/bin/vibepollo" "$APP/bin/vpcap" "$APP/lib/ld-linux-aarch64.so.1" "$APP/vibepollo.sh" 2>/dev/null
  # libvtcapture registers on the luna bus; without this role it aborts.
  mkdir -p "$LS2/roles.d" "$LS2/manifests.d" "$LS2/client-permissions.d"
  cat > "$LS2/roles.d/$ID.role.json" <<JSON
{"exeName":"$APP/bin/vpcap","type":"regular","allowedNames":["com.omegamalkior.vibepollo*","com.webos.service.capture.client*","com.webos.rm.client.*"],"permissions":[{"service":"com.omegamalkior.vibepollo*","outbound":["*"]},{"service":"com.webos.service.capture.client*","outbound":["*"]},{"service":"com.webos.rm.client.*","outbound":["com.webos.media"]}]}
JSON
  cat > "$LS2/client-permissions.d/$ID.perm.json" <<JSON
{"com.omegamalkior.vibepollo*":["all"],"com.webos.service.capture.client*":["all"],"com.webos.rm.client.*":["all"]}
JSON
  cat > "$LS2/manifests.d/$ID.json" <<JSON
{"id":"$ID","version":"1.0.0","roleFiles":["$LS2/roles.d/$ID.role.json"],"clientPermissionFiles":["$LS2/client-permissions.d/$ID.perm.json"]}
JSON
  ls-control scan-services >/dev/null 2>&1

  mkdir -p "$DATA"
  if [ ! -f "$DATA/sunshine.conf" ]; then
    cat > "$DATA/sunshine.conf" <<CONF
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

install_hook() {
  if [ -d "$INITD" ]; then
    cat > "$HOOK" <<HOOKEOF
#!/bin/sh
# Vibepollo (Moonlight host) autostart. Remove with: $APP/vibepollo.sh remove
[ -x $APP/vibepollo.sh ] && $APP/vibepollo.sh start >/dev/null 2>&1 &
HOOKEOF
    chmod +x "$HOOK"
  fi
}

reap_helpers() {
  killall vpcap 2>/dev/null || true
  pkill -f "arecord.*hw:CARD=LGSIC" 2>/dev/null || true
  pkill -f "parec.*pcm_output\.monitor" 2>/dev/null || true
  true
}

# Explicit opt-in for paired clients. Never restart or change a running session.
controls() (
  config="$DATA/sunshine.conf"
  state=$(systemctl is-active "$UNIT" 2>/dev/null)
  case "$state" in
    inactive|failed|unknown) ;;
    *) echo "Stop the host before changing controls."; exit 1 ;;
  esac
  if pidof vibepollo >/dev/null 2>&1; then
    echo "Stop the host before changing controls."; exit 1
  fi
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

case "$1" in
  controls|viewonly) controls "$1" ;;
  setup) setup ;;
  start)
    setup
    if ! systemctl is-active -q "$UNIT"; then
      if ! systemd-run --unit="$UNIT" --collect \
        -p Restart=always -p RestartSec=5 -p StartLimitIntervalSec=120 -p StartLimitBurst=5 -p LimitCORE=0 -p KillMode=control-group -p TimeoutStopSec=4 -p WorkingDirectory="$APP" \
        "$APP/bin/vibepollo" "$DATA/sunshine.conf" >>"$DATA/start.log" 2>&1; then
        echo "Failed to launch $UNIT (see $DATA/start.log)." >&2
        exit 1
      fi
    fi
    # Wait through a settle window so a fast crash-on-boot cannot arm 60-vibepollo.
    i=0
    while [ "$i" -lt "$SETTLE_TICKS" ]; do
      sleep 0.5
      if ! systemctl is-active -q "$UNIT"; then
        echo "Unit $UNIT exited during startup settle window (see $DATA/start.log)." >>"$DATA/start.log"
        echo "Unit $UNIT failed to stay active (see $DATA/start.log)." >&2
        exit 1
      fi
      i=$((i + 1))
    done
    restarts=$(systemctl show "$UNIT" -p NRestarts --value 2>/dev/null || echo 0)
    if [ "${restarts:-0}" != "0" ]; then
      echo "Unit $UNIT restarted during startup (NRestarts=$restarts, see $DATA/start.log)." >>"$DATA/start.log"
      echo "Unit $UNIT crashed on startup (see $DATA/start.log)." >&2
      exit 1
    fi
    install_hook
    ;;
  stop)
    systemctl stop "$UNIT" 2>/dev/null || true
    reap_helpers
    ;;
  status)
    systemctl is-active "$UNIT"
    pidof vibepollo vpcap
    grep -E '^[[:space:]]*(mouse|controller)[[:space:]]*=' "$DATA/sunshine.conf" 2>/dev/null
    L=$(ls -t "$DATA/sunshine.log" "$DATA"/logs/*.log 2>/dev/null | head -n 1); [ -n "$L" ] && tail -n 5 "$L"
    ;;
  remove)
    systemctl stop "$UNIT" 2>/dev/null || true
    reap_helpers
    rm -f "$HOOK" "$LS2/roles.d/$ID.role.json" "$LS2/client-permissions.d/$ID.perm.json" "$LS2/manifests.d/$ID.json"
    ls-control scan-services >/dev/null 2>&1
    ;;
  creds) "$APP/bin/vibepollo" "$DATA/sunshine.conf" --creds "$2" "$3" 2>&1 | tail -n 1 ;;
  *) echo "usage: $0 setup|start|stop|status|controls|viewonly|remove|creds <user> <pass>"; exit 1 ;;
esac
