#!/usr/bin/env python3
"""PC side of netdiag.dol: answers its discovery probe and echoes its UDP packets."""
import socket

PORT = 27900


def main():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("", PORT))
    print(f"netdiag peer listening on UDP {PORT}. Ctrl+C to stop.", flush=True)
    count = 0
    while True:
        data, addr = s.recvfrom(65535)
        if data == b"GCND?":
            print(f"GameCube found at {addr[0]}", flush=True)
            s.sendto(b"GCND!", addr)
        elif data.startswith(b"GCND"):
            s.sendto(data, addr)
            count += 1
            if count % 50 == 0:
                print(f"echoed {count} packets (last {len(data)} bytes)", flush=True)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
