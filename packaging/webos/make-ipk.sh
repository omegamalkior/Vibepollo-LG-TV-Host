#!/bin/bash
# Reproducible IPK builder for LG webOS C5 and C1.
# Usage:
#   VP_MODEL=C5  bash make-ipk.sh                  # build C5 IPK (rebuilds vpcap.c from source)
#   VP_MODEL=C1  C1_SYSROOT=/path bash make-ipk.sh # build C1 IPK (rebuilds vpcap-c1.c from source)
#   VP_MODEL=ALL C1_SYSROOT=/path bash make-ipk.sh # build both C5 and C1 IPKs
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
if [ -d "$SCRIPT_DIR/app" ]; then
  PKG_ROOT="$SCRIPT_DIR"
  APP_SRC="$PKG_ROOT/app"
  HELPER_DIR="$PKG_ROOT"
  BUILD_C5="$PKG_ROOT/build-vpcap.sh"
  BUILD_C1="$PKG_ROOT/build-c1.sh"
  DIST_ROOT="${OUT_DIR:-$PKG_ROOT/dist}"
  BUNDLE_SH="$PKG_ROOT/bundle.sh"
else
  PKG_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
  APP_SRC="$PKG_ROOT/packaging/app"
  HELPER_DIR="$PKG_ROOT/helper"
  BUILD_C5="$HELPER_DIR/build.sh"
  BUILD_C1="$HELPER_DIR/build-c1.sh"
  DIST_ROOT="${OUT_DIR:-$PKG_ROOT/dist}"
  BUNDLE_SH="$SCRIPT_DIR/bundle.sh"
fi

ID=com.omegamalkior.vibepollo
VER=$(sed -n 's/.*"version": *"\(.*\)".*/\1/p' "$APP_SRC/appinfo.json")
test -n "$VER" || { echo "Failed to read version from $APP_SRC/appinfo.json" >&2; exit 1; }
PREFIX=/media/developer/apps/usr/palm/applications/$ID
MODELS=${VP_MODEL:-C5}
if [ "$MODELS" = "ALL" ]; then
  MODELS="C5 C1"
fi

check_max_glibc() {
  local bin=$1 maxv=$2
  local found
  found=$(arm-linux-gnueabi-readelf -V "$bin" | grep -o 'GLIBC_[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -n 1 || true)
  if [ -n "$found" ]; then
    local top
    top=$(printf '%s\n%s\n' "$found" "$maxv" | sort -V | tail -n 1)
    if [ "$top" != "$maxv" ]; then
      echo "ERROR: $bin requires GLIBC_$found > max allowed GLIBC_$maxv" >&2
      exit 1
    fi
  fi
  echo "ABI check OK: $(basename "$bin") max GLIBC_${found:-none} <= GLIBC_$maxv"
}

build_one() {
  local MODEL=$1
  local W
  W=$(mktemp -d "${TMPDIR:-/tmp}/vibepollo-ipk-${MODEL}.XXXXXXXX")
  trap 'rm -rf -- "$W"' RETURN

  mkdir -p "$W/data/usr/palm/applications" "$W/data/usr/palm/packages/$ID" "$W/control" "$W/helper-build"
  VP_SKIP_VPCAP=1 bash "$BUNDLE_SH" "$W/data/usr/palm/applications/$ID" "$PREFIX" >/dev/null
  local A="$W/data/usr/palm/applications/$ID"
  cp "$APP_SRC/"* "$A/"
  chmod +x "$A/vibepollo.sh"
  sed -i "s/\"Vibepollo Host\"/\"Vibepollo Host ($MODEL)\"/" "$A/appinfo.json"

  case "$MODEL" in
    C5)
      cp "$HELPER_DIR/vpcap.c" "$BUILD_C5" "$W/helper-build/"
      (cd "$W/helper-build" && sh "$(basename "$BUILD_C5")" >/dev/null)
      check_max_glibc "$W/helper-build/vpcap" "2.38"
      cp "$W/helper-build/vpcap" "$A/bin/vpcap"
      ;;
    C1)
      local SYS="${C1_SYSROOT:-}"
      if [ -z "$SYS" ] && [ -d /root/vp/lg-c1-01a2bf61/sys ]; then
        SYS=/root/vp/lg-c1-01a2bf61/sys
      fi
      test -n "$SYS" && test -d "$SYS" || { echo "Set C1_SYSROOT to the extracted Debian buster armel sysroot" >&2; exit 1; }
      cp "$HELPER_DIR/vpcap-c1.c" "$BUILD_C1" "$W/helper-build/"
      (cd "$W/helper-build" && sh "$(basename "$BUILD_C1")" "$SYS" >/dev/null)
      check_max_glibc "$W/helper-build/vpcap-c1" "2.28"
      check_max_glibc "$W/helper-build/libx264.so.155" "2.15"
      cp "$W/helper-build/vpcap-c1" "$A/bin/vpcap"
      cp "$W/helper-build/libx264.so.155" "$A/bin/libx264.so.155"
      cp "$SYS/usr/share/doc/libx264-155/copyright" "$A/x264-copyright"
      cp /usr/share/common-licenses/GPL-2 "$A/x264-GPL-2"
      ;;
    *)
      echo "Expected VP_MODEL=C5, C1, or ALL (got $MODEL)" >&2
      exit 1
      ;;
  esac
  chmod +x "$A/bin/vpcap"

  for s in 80:icon.png 130:largeIcon.png; do
    ffmpeg -loglevel error -y -f lavfi -i "color=c=0x101418:s=${s%%:*}x${s%%:*},drawbox=x=iw*0.18:y=ih*0.25:w=iw*0.64:h=ih*0.42:color=0x2f81f7:t=fill,drawbox=x=iw*0.42:y=ih*0.67:w=iw*0.16:h=ih*0.08:color=0x2f81f7:t=fill" -frames:v 1 "$A/${s##*:}"
  done

  cat > "$W/data/usr/palm/packages/$ID/packageinfo.json" <<JSON
{"app":"$ID","id":"$ID","loc_name":"Vibepollo Host","package_format_version":2,"vendor":"omegamalkior","version":"$VER"}
JSON

  # Verify packageinfo.json and appinfo.json versions match before archiving
  local app_v pkg_v
  app_v=$(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' "$A/appinfo.json")
  pkg_v=$(sed -n 's/.*"version":"\([^"]*\)".*/\1/p' "$W/data/usr/palm/packages/$ID/packageinfo.json")
  test "$app_v" = "$VER" && test "$pkg_v" = "$VER" || { echo "Version mismatch: app=$app_v pkg=$pkg_v expected=$VER" >&2; exit 1; }

  local SIZE
  SIZE=$(du -sk "$W/data" | cut -f1)
  cat > "$W/control/control" <<CTL
Package: $ID
Version: $VER
Section: misc
Priority: optional
Architecture: all
Installed-Size: $SIZE
Maintainer: omegamalkior
Description: Vibepollo Host ($MODEL)
webOS-Package-Format-Version: 2
webOS-Packager-Version: x.y.x
CTL
  echo "2.0" > "$W/debian-binary"
  tar -C "$W/control" --owner=0 --group=0 -czf "$W/control.tar.gz" .
  tar -C "$W/data" --owner=0 --group=0 -czf "$W/data.tar.gz" .

  local OUT="$DIST_ROOT/$MODEL/${ID}_${VER}_all.ipk"
  mkdir -p "$DIST_ROOT/$MODEL"
  rm -f "$OUT"
  (cd "$W" && ar -r "$OUT" debian-binary control.tar.gz data.tar.gz 2>/dev/null)
  ls -la "$OUT"
  sha256sum "$OUT"
}

for m in $MODELS; do
  build_one "$m"
done
