#!/usr/bin/env python3
"""
1-Step Private Wi-Fi Provisioning for StickS3 Claude Capsule over USB Serial.
Your Wi-Fi password is typed locally in your terminal and saved straight to StickS3 NVS Flash.
"""

from __future__ import annotations

import getpass
import socket
import subprocess
import sys
import time
import serial
import serial.tools.list_ports


def detect_mac_ip() -> str:
    try:
        res = subprocess.run(["/sbin/ifconfig", "en0"], capture_output=True, text=True, timeout=3)
        for line in res.stdout.splitlines():
            line = line.strip()
            if line.startswith("inet ") and not line.startswith("inet 127."):
                return line.split()[1]
    except Exception:
        pass
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    except Exception:
        return "127.0.0.1"
    finally:
        s.close()


def detect_ssid() -> str:
    try:
        res = subprocess.run(
            ["/usr/sbin/ipconfig", "getsummary", "en0"],
            capture_output=True,
            text=True,
            timeout=3,
        )
        for line in res.stdout.splitlines():
            if " SSID : " in line and "BSSID" not in line:
                return line.split(" SSID : ", 1)[1].strip()
    except Exception:
        pass
    return ""


def find_stick_port() -> str:
    for p in serial.tools.list_ports.comports():
        if p.vid == 0x303A:
            return p.device
    return "/dev/cu.usbmodem101"


def main() -> None:
    port = find_stick_port()
    default_ssid = detect_ssid()
    default_ip = detect_mac_ip()

    print(f"=== StickS3 Claude Capsule Provisioning ({port}) ===")
    print("Note: StickS3 supports 2.4 GHz Wi-Fi.")
    ssid = input(f"2.4GHz Wi-Fi SSID [{default_ssid}]: ").strip() or default_ssid
    if not ssid:
        print("SSID cannot be empty.")
        sys.exit(1)
    pw = getpass.getpass(f"Wi-Fi Password for '{ssid}': ")
    ip = input(f"Mac Hub LAN IP [{default_ip}]: ").strip() or default_ip

    cmd = f"WIFI|{ssid}|{pw}|{ip}|8765\n"
    print(f"\nSending credentials to StickS3 and caching fast-reconnect BSSID+Channel...")
    with serial.Serial(port, 115200, timeout=0.5) as ser:
        ser.write(cmd.encode("utf-8"))
        ser.flush()
        deadline = time.time() + 8.0
        while time.time() < deadline:
            line = ser.readline().decode("utf-8", errors="replace").strip()
            if line:
                print("StickS3:", line)
                if line.startswith("OK|") or line.startswith("ERR|"):
                    break


if __name__ == "__main__":
    main()
