#!/bin/sh
set -eu
S=$(realpath "${1:?Debian buster armel sysroot required}")
D=$S/usr/lib/arm-linux-gnueabi
NEON_X264=$D/neon/vfp/libx264.so.155
test -f "$NEON_X264" || { echo "Missing ARMv7 NEON libx264 at $NEON_X264" >&2; exit 1; }
L=$S/lib/arm-linux-gnueabi
CC=arm-linux-gnueabi-gcc
$CC --sysroot="$S" -nostdinc -isystem "$($CC -print-file-name=include)" -isystem "$S/usr/include/arm-linux-gnueabi" -isystem "$S/usr/include" -isystem /usr/arm-linux-gnueabi/include -O3 -Wall -march=armv7-a -mfpu=neon -mfloat-abi=softfp -fPIE -nostdlib -pie -Wl,-z,relro,-z,now -o vpcap-c1 "$D/Scrt1.o" "$D/crti.o" vpcap-c1.c '-Wl,-rpath,$ORIGIN' "$NEON_X264" -L"$D" -L"$S/lib/arm-linux-gnueabi" -Wl,--start-group "$L/libdl.so.2" "$L/libpthread.so.0" "$L/libm.so.6" "$D/libc.so" -lgcc -lgcc_eh -Wl,--end-group "$D/crtn.o"
arm-linux-gnueabi-strip vpcap-c1
arm-linux-gnueabi-readelf -V vpcap-c1 | grep 'Name: GLIBC'
cp "$NEON_X264" ./libx264.so.155
