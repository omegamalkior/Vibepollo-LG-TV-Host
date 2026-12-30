#!/bin/bash
# Collects vibepollo + its shared-library closure (incl. glibc + loader) into a
# self-contained tree for the TV. Usage: bundle.sh <outdir> <install-prefix-on-tv>
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
OUT=${1:?outdir}
PREFIX=${2:?prefix on TV}
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
if [ -d "$SCRIPT_DIR/app" ]; then
  HELPER_DIR="$SCRIPT_DIR"
  DEFAULT_BLD=$(cd "$SCRIPT_DIR/../.." && pwd)/build-webos
else
  HELPER_DIR=$(cd "$SCRIPT_DIR/.." && pwd)/helper
  DEFAULT_BLD="$HOME/vp/build-aarch64"
fi
if [ -z "${BLD:-}" ]; then
  if [ -x "$HOME/vp/build-aarch64/vibepollo" ]; then
    BLD="$HOME/vp/build-aarch64"
  else
    BLD="$DEFAULT_BLD"
  fi
fi
test -x "$BLD/vibepollo" || { echo "Missing vibepollo binary at $BLD/vibepollo (set BLD=...)" >&2; exit 1; }
test -d "$BLD/assets" || { echo "Missing assets directory at $BLD/assets" >&2; exit 1; }
SEARCH=(/usr/aarch64-linux-gnu/lib /usr/lib/aarch64-linux-gnu /lib/aarch64-linux-gnu /usr/lib/aarch64-linux-gnu/pulseaudio)

rm -rf "$OUT"
mkdir -p "$OUT/bin" "$OUT/lib"
cp -L "$BLD/vibepollo" "$OUT/bin/vibepollo"
aarch64-linux-gnu-strip "$OUT/bin/vibepollo"

find_lib() {
  for d in "${SEARCH[@]}"; do
    if [ -e "$d/$1" ]; then echo "$d/$1"; return 0; fi
  done
  return 1
}

declare -A seen
queue=("$OUT/bin/vibepollo")
while [ ${#queue[@]} -gt 0 ]; do
  f=${queue[0]}; queue=("${queue[@]:1}")
  for n in $(aarch64-linux-gnu-readelf -d "$f" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p'); do
    [ -n "${seen[$n]:-}" ] && continue
    seen[$n]=1
    p=$(find_lib "$n") || { echo "MISSING $n (needed by $f)"; exit 1; }
    cp -L "$p" "$OUT/lib/$n"
    queue+=("$OUT/lib/$n")
  done
done
cp -L "$(find_lib ld-linux-aarch64.so.1)" "$OUT/lib/ld-linux-aarch64.so.1"
# glibc pieces loaded at runtime via dlopen (DNS, users)
for n in libnss_dns.so.2 libnss_files.so.2 libresolv.so.2; do
  p=$(find_lib "$n") && cp -L "$p" "$OUT/lib/$n" || true
done
for f in "$OUT"/lib/*.so*; do aarch64-linux-gnu-strip --strip-unneeded "$f" 2>/dev/null || true; patchelf --remove-rpath "$f" 2>/dev/null || true; done

patchelf --set-interpreter "$PREFIX/lib/ld-linux-aarch64.so.1" --force-rpath --set-rpath "$PREFIX/lib" "$OUT/bin/vibepollo"

# web UI + assets
# CMake links the shaders to the source checkout. A literal copy would leave
# a dangling build-machine path on the TV. Only materialize that asset link.
asset_dir="$BLD/assets"
if [ -n "$(find "$asset_dir" -type l ! -path "$asset_dir/shaders" -print -quit)" ]; then
  echo "Unexpected symlink in web assets" >&2
  exit 1
fi
if [ -L "$asset_dir/shaders" ]; then
  shader_dir=$(realpath "$asset_dir/shaders")
  case "$shader_dir" in
    */src_assets/linux/assets/shaders) ;;
    *) echo "Unexpected shader location" >&2; exit 1 ;;
  esac
  test -d "$shader_dir" && test -z "$(find "$shader_dir" -type l -print -quit)" ||
    { echo "Cannot bundle the shader directory" >&2; exit 1; }
fi
cp -rL "$asset_dir" "$OUT/assets"
# TV-native helper (32-bit); skipped when make-ipk.sh installs a freshly rebuilt model helper
if [ "${VP_SKIP_VPCAP:-0}" != "1" ]; then
  cp "$HELPER_DIR/vpcap" "$OUT/bin/vpcap"
fi
chmod +x "$OUT/bin/"*
du -sh "$OUT"; ls "$OUT/lib" | wc -l
