#!/usr/bin/env python3
"""Report which GPIO pins have buttons on them.

Enables the internal pull-up on every free GPIO and prints each press
(pin pulled to GND) and release. Skips GPIO 2/3 (I2C, OLED) and 14/15
(serial console). Needs pigpiod running. Stop mt.service first, or the
player will react to the presses too.

Usage: python3 find_buttons.py [seconds]   (default 120)
"""
import sys
import time

import pigpio

PINS = [4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27]
DURATION = float(sys.argv[1]) if len(sys.argv) > 1 else 120

# Physical header pin for each BCM GPIO, to help find the wire.
HEADER = {4: 7, 5: 29, 6: 31, 7: 26, 8: 24, 9: 21, 10: 19, 11: 23, 12: 32, 13: 33,
          16: 36, 17: 11, 18: 12, 19: 35, 20: 38, 21: 40, 22: 15, 23: 16, 24: 18,
          25: 22, 26: 37, 27: 13}

pi = pigpio.pi()
if not pi.connected:
    sys.exit("pigpiod is not running")

start = time.time()
presses = {}


def on_edge(gpio, level, tick):
    t = time.time() - start
    if level == 0:
        presses[gpio] = presses.get(gpio, 0) + 1
        print(f"{t:6.1f}s  PRESS    GPIO{gpio:<2} (header pin {HEADER[gpio]})", flush=True)
    elif level == 1:
        print(f"{t:6.1f}s  release  GPIO{gpio}", flush=True)


callbacks = []
stuck_low = []
for g in PINS:
    pi.set_mode(g, pigpio.INPUT)
    pi.set_pull_up_down(g, pigpio.PUD_UP)
    pi.set_glitch_filter(g, 20000)
time.sleep(0.2)
for g in PINS:
    if pi.read(g) == 0:
        stuck_low.append(g)
    callbacks.append(pi.callback(g, pigpio.EITHER_EDGE, on_edge))

if stuck_low:
    print("Already LOW at start (held button, or wired to GND/another device):",
          ", ".join(f"GPIO{g}" for g in stuck_low), flush=True)
print(f"Watching {len(PINS)} pins for {DURATION:.0f}s. Press each button, one at a time.", flush=True)

try:
    time.sleep(DURATION)
except KeyboardInterrupt:
    pass

for c in callbacks:
    c.cancel()
pi.stop()

print("\n=== Summary: pins that saw presses ===")
if not presses:
    print("none")
for g in sorted(presses):
    print(f"GPIO{g:<2} (header pin {HEADER[g]:>2}): {presses[g]} press(es)")
