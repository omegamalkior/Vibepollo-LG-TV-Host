#!/bin/bash
# Collects vibepollo + its shared-library closure (incl. glibc + loader) into a
# self-contained tree for the TV. Usage: bundle.sh <outdir> <install-prefix-on-tv>
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
OUT=${1:?outdir}
PREFIX=${2:?prefix on TV}
BLD=${BLD:-$(cd "$(dirname "$0")/../.." && pwd)/build-webos}
HERE=$(cd "$(dirname "$0")" && pwd)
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
cp -r "$BLD/assets" "$OUT/assets"
# TV-native helper (32-bit)
cp "$HERE/vpcap" "$OUT/bin/vpcap"
chmod +x "$OUT/bin/"*
du -sh "$OUT"; ls "$OUT/lib" | wc -l
