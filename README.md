# musicPlayer

A standalone MP3 player for a **Raspberry Pi Zero W** with a 128×64 SSD1306 OLED, a phone-style keypad and Bluetooth headphones.

It plays every `.mp3` under `~/Music` through PipeWire and has on-screen menus for picking songs, Bluetooth headphones and the audio output.

<table>
  <tr>
    <td align="center"><img src="images/now-playing.jpg" width="240" alt="Now-playing screen: song title, progress bar, elapsed and total time, pause icon, track 1/13"></td>
    <td align="center"><img src="images/song-list.jpg" width="240" alt="Song list menu with the Shuffle toggle and the playing song highlighted"></td>
    <td align="center"><img src="images/bluetooth-menu.jpg" width="240" alt="Bluetooth menu: Scan for devices, paired OnePlus Nord Buds, Wi-Fi toggle"></td>
  </tr>
  <tr>
    <td align="center">Now playing</td>
    <td align="center">Song list (key 9)</td>
    <td align="center">Bluetooth menu (key 1)</td>
  </tr>
</table>

## Hardware

| Part | Connection |
|---|---|
| Raspberry Pi Zero W | Raspberry Pi OS Bookworm (Lite) |
| SSD1306 OLED, 128×64 | I²C (GPIO 2/3) |
| Keypad (3×3 + 0), buttons to GND | see below |
| Bluetooth | USB dongle (onboard Bluetooth disabled with `dtoverlay=disable-bt`) |

### Keypad

| Key | GPIO | Playing screen | In a menu |
|---|---|---|---|
| 1 | 6  | Bluetooth menu | close |
| 2 | 4  | Volume + (hold to repeat) | up |
| 3 | 13 | Audio output menu | close |
| 4 | 17 | Previous track (restarts the song after 3 s) | back |
| 5 | 22 | Play / pause | select |
| 6 | 5  | Next track | select |
| 8 | 27 | Volume − (hold to repeat) | down |
| 9 | 23 | Song list (first item toggles shuffle) | close |

Keys 7 and 0 are not wired. Use [`tools/find_buttons.py`](tools/find_buttons.py) to find which GPIO each key is on. To remap them, edit the `KEY*` / `BTN_*` constants at the top of [`mt.cpp`](mt.cpp).

## Features

- Sorted playlist of `~/Music` (subfolders included), rescanned when it wraps around; shuffle
- One long-running `mpg123 -R` (remote-control mode): songs switch without reopening the audio stream
- **Bluetooth menu:** scan and pair, connect, disconnect or forget devices, and a Wi-Fi on/off toggle
- Auto-reconnects the last headphones and repairs "connected but no audio" states
- **Audio output menu:** switches the PipeWire default sink and moves the playing stream
- Volume changes run on a worker thread, so the keys respond at once. The volume is saved and re-applied when headphones connect, because Bluetooth earbuds report their own (often maximum) level
- Settings live in `~/.config/mt.conf` (`shuffle`, `bt_device`, `volume`)

## Dependencies (on the Pi)

```bash
sudo apt install mpg123 mp3info pigpio pipewire pipewire-pulse wireplumber \
                 libspa-0.2-bluetooth pulseaudio-utils bluez g++
```

You also need the [ArduiPi_OLED](https://github.com/hallard/ArduiPi_OLED) library (`libssd1306`) and `libbcm2835` installed in `/usr/local`, `pigpiod` running, and lingering enabled for the audio user (`loginctl enable-linger <user>`) so that PipeWire starts at boot.

## Build and deploy

From a computer that can SSH to the Pi:

```bash
./deploy.sh                          # default: rakesh@10.50.53.31
PI=user@raspberrypi.local ./deploy.sh
```

This copies `mt.cpp` and `mt.service` to the Pi, compiles there (about 5 minutes on a Pi Zero; low-priority and memory-capped so the Pi stays responsive), installs the systemd unit and restarts the player.

To compile by hand on the Pi:

```bash
g++ -O2 -o mt mt.cpp -lpigpiod_if2 -lssd1306 -lbcm2835 -li2c -lrt -pthread -latomic
```

The player runs as root (needed for the OLED library) and starts `mpg123` and `pactl` as the audio user. Paths, the audio user and the default Bluetooth device are set at the top of `mt.cpp`.

## Known issues

- Cheap "CSR 0a12:0001" clone dongles can lose the Bluetooth bond: the headphones reject the stored link key after a while and have to be paired again. A dongle with a genuine chip (for example Realtek RTL8761B) avoids this.
- The first song after boot can fail once while PipeWire is still starting; the player retries automatically.
