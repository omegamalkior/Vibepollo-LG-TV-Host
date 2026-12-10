#!/bin/sh
# Vibepollo host for rooted LG webOS TVs. Must run as root.
#   vibepollo.sh setup   - register the capture helper on the luna bus, create config, install the boot hook
#   vibepollo.sh start   - setup + start the server as a systemd transient unit (auto-restart)
#   vibepollo.sh stop    - stop the server
#   vibepollo.sh status  - show state
#   vibepollo.sh remove  - stop and remove the boot hook + luna registration (keeps config)
APP=/media/developer/apps/usr/palm/applications/com.omegamalkior.vibepollo
DATA=/media/developer/vibepollo
LS2=/var/luna-service2-dev
ID=com.omegamalkior.vibepollo.vpcap
HOOK=/var/lib/webosbrew/init.d/60-vibepollo
UNIT=vibepollo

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

  if [ -d /var/lib/webosbrew/init.d ]; then
    cat > "$HOOK" <<HOOKEOF
#!/bin/sh
# Vibepollo (Moonlight host) autostart. Remove with: $APP/vibepollo.sh remove
[ -x $APP/vibepollo.sh ] && $APP/vibepollo.sh start >/dev/null 2>&1 &
HOOKEOF
    chmod +x "$HOOK"
  fi
}

case "$1" in
  setup) setup ;;
  start)
    setup
    systemctl is-active -q $UNIT || systemd-run --unit=$UNIT --collect \
      -p Restart=always -p RestartSec=5 -p LimitCORE=0 -p WorkingDirectory="$APP" \
      "$APP/bin/vibepollo" "$DATA/sunshine.conf" >/dev/null 2>&1
    ;;
  stop) systemctl stop $UNIT 2>/dev/null; killall vpcap 2>/dev/null; true ;;
  status)
    systemctl is-active $UNIT
    pidof vibepollo vpcap
    L=$(ls -t "$DATA"/logs/*.log 2>/dev/null | head -n 1); [ -n "$L" ] && tail -n 5 "$L"
    ;;
  remove)
    systemctl stop $UNIT 2>/dev/null; killall vpcap 2>/dev/null
    rm -f "$HOOK" "$LS2/roles.d/$ID.role.json" "$LS2/client-permissions.d/$ID.perm.json" "$LS2/manifests.d/$ID.json"
    ls-control scan-services >/dev/null 2>&1
    ;;
  creds) "$APP/bin/vibepollo" "$DATA/sunshine.conf" --creds "$2" "$3" 2>&1 | tail -n 1 ;;
  *) echo "usage: $0 setup|start|stop|status|remove|creds <user> <pass>"; exit 1 ;;
esac
