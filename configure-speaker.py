"""Save a named WiiM player or group leader on the DeepDeck over USB."""
import argparse
import ipaddress
import time

import serial


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="DeepDeck USB serial port")
    parser.add_argument("slot", type=int, choices=(1, 2, 3))
    parser.add_argument("name", help="Speaker label, up to 14 ASCII characters")
    parser.add_argument("ip", type=ipaddress.IPv4Address)
    args = parser.parse_args()
    if not 1 <= len(args.name) <= 14 or not args.name.isascii() or not args.name.isprintable():
        parser.error("name must be 1–14 printable ASCII characters")
    networks = ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")
    if not any(args.ip in ipaddress.ip_network(network) for network in networks):
        parser.error("use the speaker's private local IPv4 address")
    with serial.Serial(args.port, 115200, timeout=0.5) as port:
        input("Open Menu > 9 WiiM, press the left knob for the picker, then press Return here. ")
        port.reset_input_buffer()
        port.write(f"\nSPEAKER\t{args.slot}\t{args.name}\t{args.ip}\n".encode())
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            reply = port.readline().strip()
            if reply == b"SPEAKER SAVED":
                print(f"Saved {args.name} in slot {args.slot}. Press that number in the picker.")
                return
            if reply == b"SPEAKER CONFIG ERROR":
                raise SystemExit("DeepDeck rejected the speaker settings.")
    raise SystemExit("No response. Verify WiiM mode is open and retry.")


if __name__ == "__main__":
    main()
