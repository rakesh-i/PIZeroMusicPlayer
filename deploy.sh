#!/usr/bin/env bash
# Copy the player to the Pi, build it there, and restart the service.
# Usage: ./deploy.sh            (uses rakesh@10.50.53.31)
#        PI=rakesh@raspberrypi.local ./deploy.sh
set -euo pipefail
cd "$(dirname "$0")"

PI="${PI:-rakesh@10.50.53.31}"

scp mt.cpp mt.service "$PI":~/
ssh "$PI" '
  set -e
  # Low priority + low-memory GCC settings + a memory cap, so a build can
  # never freeze the Pi Zero (427 MB RAM, no swap). Takes ~5 minutes.
  ulimit -v 380000
  nice -n 19 g++ -O2 --param ggc-min-expand=20 --param ggc-min-heapsize=32768 -o mt.new mt.cpp -lpigpiod_if2 -lssd1306 -lbcm2835 -li2c -lrt -pthread -latomic
  sudo install -m 644 mt.service /etc/systemd/system/mt.service
  sudo systemctl daemon-reload
  sudo systemctl stop mt
  mv mt.new mt
  sudo systemctl start mt
  systemctl --no-pager status mt | head -5
'
