#!/usr/bin/env python3
"""
STM32 Bootloader upgrade tool (phase B).

Protocol:
  1. send 'U' (0x55), wait "UPGRADE"
  2. send 4-byte firmware size (little-endian), wait "READY"
  3. send firmware bytes
  4. send 4-byte CRC32 (little-endian)
  5. wait "DONE"

Dependency: pyserial  (pip install pyserial)
Usage: python tools/upgrade.py
"""

import serial
import struct
import zlib
import time
import sys

# ===== CONFIG =====
PORT     = "COM4"                            # change to your USB-TTL COM port
BAUD     = 115200
BIN_FILE = r"mdk/Objects/stm32f407.bin"      # path to APP .bin


def read_until(ser, token, timeout_s):
    start = time.time()
    data  = b""
    while time.time() - start < timeout_s:
        chunk = ser.read(1)
        if chunk:
            data += chunk
            sys.stdout.write(chunk.decode("ascii", errors="replace"))
            sys.stdout.flush()
            if data.endswith(token):
                return data
    return data


def main():
    with open(BIN_FILE, "rb") as f:
        firmware = f.read()
    size = len(firmware)
    crc  = zlib.crc32(firmware) & 0xFFFFFFFF

    print("[*] firmware: %s" % BIN_FILE)
    print("[*] size     = %d bytes (0x%08X)" % (size, size))
    print("[*] crc32    = 0x%08X" % crc)

    ser = serial.Serial(PORT, BAUD, timeout=1)

    ser.write(b"U")
    print("[*] sent 'U', waiting UPGRADE ...")
    if b"UPGRADE" not in read_until(ser, b"UPGRADE\r\n", 5):
        print("[!] no UPGRADE response")
        ser.close()
        return

    ser.write(struct.pack("<I", size))
    print("\n[*] sent size, waiting READY (chip erase may take seconds) ...")
    if b"READY" not in read_until(ser, b"READY\r\n", 60):
        print("[!] no READY response")
        ser.close()
        return

    print("\n[*] sending firmware ...")
    ser.write(firmware)

    ser.write(struct.pack("<I", crc))
    print("[*] sent crc32, waiting result ...")

    if b"DONE" in read_until(ser, b"DONE\r\n", 120):
        print("\n[+] UPGRADE SUCCESS!")
    else:
        print("\n[!] upgrade failed (check CRC OK / PROG messages above)")

    ser.close()


if __name__ == "__main__":
    main()