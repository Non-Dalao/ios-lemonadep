#!/usr/bin/env python3
import socket, sys, os
out = sys.argv[1] if len(sys.argv) > 1 else "/home/non-dalao/seagate/ios-lemonadep-work/logs/live-usb.log"
os.makedirs(os.path.dirname(out), exist_ok=True)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("0.0.0.0", 5140))
with open(out, "ab", buffering=0) as f:
    while True:
        data, _ = s.recvfrom(65535)
        f.write(data)
