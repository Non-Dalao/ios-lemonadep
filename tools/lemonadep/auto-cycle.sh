#!/usr/bin/env bash
set -e
IMG="$1"
LOG="${2:-$HOME/seagate/ios-lemonadep-work/logs/live-auto.log}"
if [ -z "$IMG" ] || [ ! -f "$IMG" ]; then
    echo "Usage: auto-cycle.sh <boot.img> [logfile]"
    exit 1
fi
echo "[1] Sending BL to 192.168.7.2:5141..."
python3 ~/seagate/ios-lemonadep-work/usb-ctrl.py BL 2.0 || echo "WARN: BL no reply (maybe already in BL)"
sleep 1
echo "[2] Waiting for Fastboot (timeout 35s)..."
timeout 35 sudo fastboot boot "$IMG"
echo "[3] fastboot boot OK! Restarting UDP 5140 logger -> $LOG"
pkill -f udp-log.py 2>/dev/null || true
rm -f "$LOG"
nohup python3 ~/seagate/ios-lemonadep-work/udp-log.py "$LOG" >/dev/null 2>&1 &
echo "[4] Waiting for USB-ECM 192.168.7.2 PING (up to 45s)..."
for i in $(seq 1 45); do
    if python3 ~/seagate/ios-lemonadep-work/usb-ctrl.py PING 1.0 2>/dev/null | grep -q PONG; then
        echo "[5] PHONE ONLINE at t=${i}s! PING => PONG"
        python3 ~/seagate/ios-lemonadep-work/usb-ctrl.py DISP 2.0 || true
        exit 0
    fi
    sleep 1
done
echo "[!] Timed out waiting for PING!"
lsusb
ip -br addr
exit 1
