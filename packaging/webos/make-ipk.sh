#!/bin/bash
# Builds the installable IPK. Run in WSL after build-vpcap.sh, configure.sh and build.sh.
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
HERE=$(cd "$(dirname "$0")" && pwd)
ID=com.omegamalkior.vibepollo
VER=$(sed -n 's/.*"version": *"\(.*\)".*/\1/p' "$HERE/app/appinfo.json")
PREFIX=/media/developer/apps/usr/palm/applications/$ID
W=${TMPDIR:-/tmp}/vibepollo-ipk-work
rm -rf "$W"; mkdir -p "$W/data/usr/palm/applications" "$W/data/usr/palm/packages/$ID" "$W/control"
bash "$HERE/bundle.sh" "$W/data/usr/palm/applications/$ID" "$PREFIX" >/dev/null
A=$W/data/usr/palm/applications/$ID
cp "$HERE/app/"* "$A/"
chmod +x "$A/vibepollo.sh"
for s in 80:icon.png 130:largeIcon.png; do
  ffmpeg -loglevel error -y -f lavfi -i "color=c=0x101418:s=${s%%:*}x${s%%:*},drawbox=x=iw*0.18:y=ih*0.25:w=iw*0.64:h=ih*0.42:color=0x2f81f7:t=fill,drawbox=x=iw*0.42:y=ih*0.67:w=iw*0.16:h=ih*0.08:color=0x2f81f7:t=fill" -frames:v 1 "$A/${s##*:}"
done
cat > "$W/data/usr/palm/packages/$ID/packageinfo.json" <<JSON
{"app":"$ID","id":"$ID","loc_name":"Vibepollo Host","package_format_version":2,"vendor":"omegamalkior","version":"$VER"}
JSON
SIZE=$(du -sk "$W/data" | cut -f1)
cat > "$W/control/control" <<CTL
Package: $ID
Version: $VER
Section: misc
Priority: optional
Architecture: all
Installed-Size: $SIZE
Maintainer: omegamalkior
Description: Vibepollo Host
webOS-Package-Format-Version: 2
webOS-Packager-Version: x.y.x
CTL
echo "2.0" > "$W/debian-binary"
tar -C "$W/control" --owner=0 --group=0 -czf "$W/control.tar.gz" .
tar -C "$W/data" --owner=0 --group=0 -czf "$W/data.tar.gz" .
OUT=$HERE/dist/${ID}_${VER}_all.ipk
mkdir -p "$HERE/dist"; rm -f "$OUT"
(cd "$W" && ar -r "$OUT" debian-binary control.tar.gz data.tar.gz 2>/dev/null)
ls -la "$OUT"; sha256sum "$OUT"
