#!/usr/bin/env python3
import socket, sys
cmd = sys.argv[1] if len(sys.argv) > 1 else "PING"
timeout = float(sys.argv[2]) if len(sys.argv) > 2 else 3.0
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(timeout)
s.sendto(cmd.encode(), ("192.168.7.2", 5141))
try:
    data, addr = s.recvfrom(4096)
    print(f"{cmd} => {data.decode(errors='replace').strip()}")
except Exception as e:
    print(f"{cmd} => ERR: {e}")
    sys.exit(1)
