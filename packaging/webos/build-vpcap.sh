#!/bin/sh
# Cross-build vpcap for webOS (32-bit ARM EABI soft-float; uses the TV's glibc/gstreamer at runtime)
set -e
cd "$(dirname "$0")"
export PKG_CONFIG_LIBDIR=/usr/lib/arm-linux-gnueabi/pkgconfig:/usr/share/pkgconfig
arm-linux-gnueabi-gcc -O2 -Wall -o vpcap vpcap.c $(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0) -ldl -lpthread -Wl,--as-needed
arm-linux-gnueabi-strip vpcap
echo "newest glibc symbol needed (TV has 2.39):"; arm-linux-gnueabi-objdump -T vpcap | grep -o "GLIBC_[0-9.]*" | sort -uV | tail -1
