#!/bin/sh
# Host unit tests for source/usb.c transport, framing, alignment, ZLP, and abort logic.
set -e
cd "$(dirname "$0")/.."
: "${CC:=cc}"
mkdir -p build-host
. ./test/host_env.sh

# shellcheck disable=SC2086
$CC -std=c11 -Wall -Wextra -Werror -g -O1 $SAN $NBE_HOST_CFLAGS \
    source/usb.c source/bis.c source/bisfs.c source/nbe_fmt.c test/shim/shim.c \
    test/test_usb_transport.c \
    -o build-host/test_usb_transport
timeout 60 ./build-host/test_usb_transport
