#!/bin/sh
# End-to-end test: real usb_pull.py / net_pull.py --usb against real source/usb.c + source/bis.c
# through a temporary mock PyUSB package over a loopback USB packet simulator.
set -e
cd "$(dirname "$0")/.."
: "${CC:=cc}"
: "${PYTHON:=python3}"
PORT="${USB_TEST_PORT:-28944}"
WORK="$PWD/build-host/usb"
rm -rf "$WORK"
mkdir -p "$WORK/images" "$WORK/out" "$WORK/mockusb/usb"
. ./test/host_env.sh

# shellcheck disable=SC2086
$CC -std=c11 -Wall -Wextra -Werror -g -O1 $SAN $NBE_HOST_CFLAGS \
    source/usb.c source/bis.c source/bisfs.c source/nbe_fmt.c test/shim/shim.c test/test_usb.c \
    -o build-host/test_usb

cat > "$WORK/mockusb/usb/__init__.py" <<'PY'
PY
cat > "$WORK/mockusb/usb/util.py" <<'PY'
ENDPOINT_IN = 0x80
ENDPOINT_OUT = 0x00
ENDPOINT_TYPE_BULK = 2

def endpoint_direction(addr):
    return addr & 0x80

def endpoint_type(attr):
    return attr & 0x03

def find_descriptor(intf, custom_match=None):
    for ep in intf:
        if custom_match is None or custom_match(ep):
            return ep
    return None

def claim_interface(dev, num):
    dev._claimed = num

def release_interface(dev, num):
    dev._claimed = None

def dispose_resources(dev):
    dev._close()
PY
cat > "$WORK/mockusb/usb/core.py" <<'PY'
import errno
import os
import socket
import struct

class USBError(Exception):
    def __init__(self, msg, errno_val=None):
        super().__init__(msg)
        self.errno = errno_val

class USBTimeoutError(USBError):
    def __init__(self, msg="timeout"):
        super().__init__(msg, errno.ETIMEDOUT)

class NoBackendError(Exception):
    pass

class _Ep:
    def __init__(self, addr, mps):
        self.bEndpointAddress = addr
        self.bmAttributes = 2 # bulk
        self.wMaxPacketSize = mps

class _Intf:
    def __init__(self, mps):
        self.bInterfaceNumber = 0
        self.bInterfaceClass = 0xFF
        self._eps = [_Ep(0x81, mps), _Ep(0x01, mps)]
    def __iter__(self):
        return iter(self._eps)

class _Cfg:
    def __init__(self, mps):
        self._intfs = [_Intf(mps)]
    def __iter__(self):
        return iter(self._intfs)

class _Device:
    def __init__(self, port, mps):
        self._port = port
        self._mps = mps
        self._sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        self._stalled = False
        self._buf = bytearray()

    def _close(self):
        try:
            self._sock.close()
        except OSError:
            pass

    def _recv_exact(self, n):
        out = bytearray()
        while len(out) < n:
            chunk = self._sock.recv(n - len(out))
            if not chunk:
                raise USBError("disconnected", errno.ENODEV)
            out.extend(chunk)
        return bytes(out)

    def _send_frame(self, kind, data):
        hdr = struct.pack(">BI", ord(kind), len(data))
        self._sock.sendall(hdr + data)

    def is_kernel_driver_active(self, _):
        return False

    def detach_kernel_driver(self, _):
        pass

    def set_configuration(self):
        pass

    def get_active_configuration(self):
        return _Cfg(self._mps)

    def clear_halt(self, addr):
        if addr == 0x81:
            self._stalled = False
            self._buf.clear()
            self._send_frame("C", b"")

    def write(self, addr, data, timeout=1000):
        self._sock.settimeout(timeout / 1000.0 if timeout else None)
        try:
            self._send_frame("O", bytes(data))
        except socket.timeout:
            raise USBTimeoutError()
        except OSError as e:
            raise USBError(str(e), errno.ENODEV)
        return len(data)

    def read(self, addr, size, timeout=1000):
        if size % self._mps != 0:
            raise USBError("LIBUSB_ERROR_OVERFLOW: size %d not multiple of mps %d" % (size, self._mps), errno.EOVERFLOW)
        if self._stalled:
            raise USBError("stall", errno.EPIPE)
        if self._buf:
            take = min(size, len(self._buf))
            out = bytes(self._buf[:take])
            del self._buf[:take]
            return out
        self._sock.settimeout(timeout / 1000.0 if timeout else None)
        try:
            hdr = self._recv_exact(5)
        except socket.timeout:
            raise USBTimeoutError()
        kind = chr(hdr[0])
        length = struct.unpack(">I", hdr[1:5])[0]
        payload = self._recv_exact(length) if length else b""
        if kind == "S":
            self._stalled = True
            raise USBError("stall", errno.EPIPE)
        if kind == "Z":
            return b""
        if kind == "I":
            if len(payload) > size:
                self._buf.extend(payload[size:])
                return payload[:size]
            return payload
        raise USBError("unexpected frame " + kind, errno.EIO)

def find(idVendor=None, idProduct=None, backend=None):
    port = int(os.environ["NBE_MOCK_USB_PORT"])
    mps = int(os.environ.get("NBE_MOCK_USB_MPS", "512"))
    if idVendor != 0x057E or idProduct != 0x3000:
        return None
    if os.environ.get("NBE_MOCK_USB_REQUIRE_BACKEND") == "1":
        if backend != "mock-libusb-package":
            return None
    return _Device(port, mps)
PY
cat > "$WORK/mockusb/libusb_package.py" <<'PY'
import os

def get_libusb1_backend():
    if os.environ.get("NBE_MOCK_USB_REQUIRE_BACKEND") == "1":
        return "mock-libusb-package"
    return None
PY

SERVER=""
cleanup() {
    if [ -n "$SERVER" ]; then kill "$SERVER" 2>/dev/null || true; wait "$SERVER" 2>/dev/null || true; fi
    if [ "${NBE_KEEP_TMP:-0}" != 1 ]; then rm -rf "$WORK"; fi
}
trap cleanup EXIT

start_server() {
    if [ -n "$SERVER" ]; then kill "$SERVER" 2>/dev/null || true; wait "$SERVER" 2>/dev/null || true; fi
    build-host/test_usb "$@" > "$WORK/server.log" 2>&1 &
    SERVER=$!
    for _ in $(seq 1 50); do
        grep -q "listening on" "$WORK/server.log" 2>/dev/null && return 0
        sleep 0.05
    done
    echo "FAIL: test_usb server did not start"
    cat "$WORK/server.log"
    exit 1
}

export PYTHONPATH="$WORK/mockusb"
export NBE_MOCK_USB_PORT="$PORT"
export NBE_MOCK_USB_MPS=512

echo "Scenario 1: stale bytes + drop-after STALL + clear_halt + SYNC + resume + verify"
start_server "$PORT" drop-after=100000 stale-before-sync=3000 mps=512 \
    "30=$WORK/images/p30.bin:200000:7" "0=$WORK/images/p0.bin:4096:8"

timeout 60 "$PYTHON" usb_pull.py --timeout 10 ping | grep -qx "PONG"
echo "  usb_pull.py ping: ok"

timeout 60 "$PYTHON" net_pull.py --usb --timeout 10 ping | grep -qx "PONG"
echo "  net_pull.py --usb ping: ok"

timeout 60 "$PYTHON" usb_pull.py --timeout 10 list --out "$WORK/out/list.txt" > /dev/null
grep -q "usb_pull.py read" "$WORK/out/list.txt"
grep -q "BootPartition1Root" "$WORK/out/list.txt"
grep -q "User" "$WORK/out/list.txt"
echo "  list: ok"

timeout 60 "$PYTHON" usb_pull.py --timeout 10 read 30 0 0 "$WORK/out/p30.bin" --resume --retries 5 2> "$WORK/out/read30.err"
grep -q "transfer broke" "$WORK/out/read30.err"
grep -q "asking again from 64.00 KiB" "$WORK/out/read30.err"
grep -q "whole file checks out" "$WORK/out/read30.err"
cmp "$WORK/out/p30.bin" "$WORK/images/p30.bin"
(cd "$WORK/out" && sha256sum -c p30.bin.sha256)
echo "  read with STALL recovery & resume: ok"

timeout 60 "$PYTHON" usb_pull.py --timeout 10 verify 30 0 200000 "$WORK/out/p30.bin" --piece 65536 > "$WORK/out/verify.txt" 2> "$WORK/out/verify.err"
[ "$(grep -c '^ok ' "$WORK/out/verify.txt")" -eq 4 ]
echo "  verify ok: ok"

cp "$WORK/out/p30.bin" "$WORK/out/p30-bad.bin"
printf '\377\377\377\377' | dd of="$WORK/out/p30-bad.bin" bs=1 seek=70000 conv=notrunc status=none
if timeout 60 "$PYTHON" usb_pull.py --timeout 10 verify 30 0 200000 "$WORK/out/p30-bad.bin" --piece 65536 > "$WORK/out/verify-bad.txt" 2> "$WORK/out/verify-bad.err"; then
    echo "FAIL: verify accepted corrupted file"
    exit 1
fi
grep -q "^MISMATCH 65536 65536" "$WORK/out/verify-bad.txt"
grep -q "4 bytes differ from the file" "$WORK/out/verify-bad.txt"
echo "  verify mismatch + reread diff: ok"

echo "Scenario 2: Full Speed (mps=64) exact-packet-multiple ZLP"
PORT2=$((PORT + 1))
export NBE_MOCK_USB_PORT="$PORT2"
export NBE_MOCK_USB_MPS=64
start_server "$PORT2" mps=64 "0=$WORK/images/p0.bin:4096:8"
timeout 60 "$PYTHON" usb_pull.py --timeout 10 read 0 0 4096 "$WORK/out/p0.bin" 2> "$WORK/out/p0.err"
cmp "$WORK/out/p0.bin" "$WORK/images/p0.bin"
echo "  Full Speed ZLP read: ok"

echo "Scenario 3: libusb_package backend preferred over shadowing default backend"
NBE_MOCK_USB_REQUIRE_BACKEND=1 timeout 60 "$PYTHON" usb_pull.py --timeout 10 ping | grep -qx "PONG"
echo "  libusb_package backend selection: ok"

echo "usb_test.sh: all passed"
