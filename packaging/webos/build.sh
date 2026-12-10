#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
HERE=$(cd "$(dirname "$0")" && pwd)
BLD=${BLD:-$(cd "$HERE/../.." && pwd)/build-webos}
cd "$BLD" && ninja "${@:-sunshine}"
