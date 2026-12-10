"""Provision the DeepDeck with its local WiiM target over USB."""
import argparse
import getpass
import ipaddress
import time

import serial


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="DeepDeck USB serial port")
    args = parser.parse_args()
    ssid = input("2.4 GHz Wi-Fi network name: ")
    password = getpass.getpass("Wi-Fi password (hidden): ")
    try:
        ip = ipaddress.IPv4Address(input("WiiM local IPv4 address: ").strip())
    except ipaddress.AddressValueError as exc:
        raise SystemExit(f"Invalid WiiM address: {exc}") from exc
    networks = ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")
    if not any(ip in ipaddress.ip_network(network) for network in networks):
        raise SystemExit("Enter the WiiM's private local IPv4 address.")
    if not 1 <= len(ssid.encode()) <= 32 or len(password.encode()) > 64:
        raise SystemExit("Network name must be 1–32 bytes and password at most 64 bytes.")
    if any(ch in ssid or ch in password for ch in "\t\r\n\0"):
        raise SystemExit("Network name and password cannot contain tabs or line breaks.")
    with serial.Serial(args.port, 115200, timeout=0.5) as port:
        input("Open Menu > 9 WiiM on the DeepDeck, then press Return here. ")
        port.reset_input_buffer()
        port.write(f"\nWIIM\t{ssid}\t{password}\t{ip}\n".encode())
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            line = port.readline().strip()
            if line == b"WIIM SAVED":
                print("Saved. Wait for WiFi: Connected, then press a preset.")
                return
            if line == b"WIIM CONFIG ERROR":
                raise SystemExit("The DeepDeck rejected the settings.")
    raise SystemExit("No response. Verify Menu > 9 WiiM is open and retry.")


if __name__ == "__main__":
    main()
