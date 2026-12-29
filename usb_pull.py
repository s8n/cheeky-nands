#!/usr/bin/env python3
# /// script
# dependencies = [
#     "pyusb",
#     "libusb-package; sys_platform == 'win32'",
# ]
# ///
"""Pull partition bytes over USB from a console running cheeky-nands with its USB raw reader
on (L in the app, VID 057E / PID 3000).

    usb_pull.py ping
    usb_pull.py list [--out FILE]
    usb_pull.py read <id> <start> <length> <file> [--resume] [--retries N]
                                                  [--verify auto|yes|no] [--force]
    usb_pull.py verify <id> <start> <length> <file> [--piece N] [--count N] [--reread N]

Requires pyusb and libusb (on Windows: `pip install pyusb libusb-package`, and bind WinUSB to
057E:3000 with Zadig; or run with `uv run usb_pull.py`). On Linux, you may need a udev rule
granting access to 057E:3000.
"""
import sys

import net_pull


if __name__ == "__main__":
    net_pull.main(sys.argv[1:], default_usb=True, prog="usb_pull.py")
