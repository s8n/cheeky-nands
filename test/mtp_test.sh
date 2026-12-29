#!/bin/sh
# Host tests for the read-only MTP 1.1 responder (source/mtp.c).
set -e
cd "$(dirname "$0")/.."
: "${CC:=cc}"
WORK="$PWD/build-host/mtp"
rm -rf "$WORK"
mkdir -p "$WORK"
. ./test/host_env.sh

# shellcheck disable=SC2086
$CC -std=c11 -Wall -Wextra -Werror -g -O1 $SAN $NBE_HOST_CFLAGS \
    source/mtp.c source/usb.c source/bis.c source/bisfs.c source/nbe_fmt.c test/shim/shim.c \
    test/test_mtp.c \
    -o build-host/test_mtp
rc=0
timeout 60 ./build-host/test_mtp "$WORK" || rc=$?
if [ "${NBE_KEEP_TMP:-0}" != 1 ]; then rm -rf "$WORK"; fi
exit $rc
