# AtomS3-Lite-Dongle

Turns an **M5Stack AtomS3 Lite** (ESP32-S3, native USB) into a pocket USB dongle with
four modes, switched with its one button. It's the small sibling of
[Swiss-Army-Knife](../Swiss-Army-Knife/) and uses the same USB bridge code.

| Mode | How to get there | LED | The computer sees |
|---|---|---|---|
| **Hunter** | default at power-on | orange | USB Ethernet adapter with a device-finder web app at `http://192.168.7.1` (works on iPhone) |
| **BLE adapter** | click the button | solid blue (brighter once the computer has set it up) | USB Bluetooth controller, class E0/01/01, **LE only** |
| **Wi-Fi adapter** | click again | blinking (see below) | USB Ethernet adapter (CDC-NCM) bridged to Wi-Fi |
| **Sniffer** | click again | cyan | USB serial port streaming captured Wi-Fi frames + BLE advertisements, for Kismet / Wireshark, plus a read-only USB drive `ATOMS3` with the bridge apps |

Click again to go back to Hunter (orange → blue → blinking → cyan → orange). Each switch is a quick reboot: the LED flashes white and
the computer sees one device unplug and the other appear. Unplugging always returns to
Hunter mode next time. The Wi-Fi network is remembered.

### Host support

| | macOS | Windows | Linux |
|---|---|---|---|
| Wi-Fi adapter | ✅ built-in driver | ✅ Windows 11 built-in driver | ✅ `cdc_ncm` |
| BLE adapter | ❌ macOS refuses third-party Bluetooth adapters | ⚠️ LE-only radios may not be accepted | ✅ `btusb` / BlueZ |
| Sniffer | ✅ **AtomS3 Sniffer.app** (tested with Kismet + Wireshark) | Wireshark via `atoms3-sniff.ps1` (untested on real Windows) | ✅ (helper script) |
| Hunter | ✅ any browser (also iPhone / iPad with USB-C) | ✅ built-in NCM driver | ✅ `cdc_ncm` |

## Wi-Fi mode

LED meanings:

| LED | Meaning |
|---|---|
| fast yellow blink | connecting / reconnecting |
| **slow green blink** | connected, the computer's USB network is live |
| slow purple blink | **setup hotspot is open** |
| red flash | the last connection attempt failed |

### First-time setup (phone hotspot)

1. Click the button twice to enter Wi-Fi mode. With no saved network, the LED blinks purple.
2. On your phone, join the Wi-Fi network **`AtomS3-Setup-XXXX`** (open, no password).
   A "sign in to network" page should pop up. If it doesn't, browse to `http://192.168.4.1`.
3. Pick your network, type the password, tap **Connect**.
4. Slow green blink = connected and saved. The hotspot closes by itself.
   If it goes back to purple, rejoin the hotspot: the page says why it failed.

To change networks later, **hold the button for 2 seconds** in Wi-Fi mode. That reopens
the setup hotspot (the current connection keeps working meanwhile). Hold again to close
it without changing anything. Up to 6 networks are remembered, and the strongest saved
network in range is joined automatically.

Notes:
- The computer gets its IP address from your router via DHCP. The AtomS3 bridges
  Ethernet frames, it isn't a NAT router. Turn the computer's own Wi-Fi off (or put the
  USB adapter first in the network service order) so traffic actually goes through it.
- 2.4 GHz networks only. Expect about 5–8 Mbit/s (USB full-speed is the bottleneck).
- Captive-portal networks (hotel sign-in pages) work: the sign-in page shows up on the computer.

## BLE mode

- Linux: `bluetoothctl list` shows the new controller. `bluetoothctl scan le`, `btmgmt info`,
  and BLE apps work as with any dongle.
- The ESP32-S3 radio is **Bluetooth LE only**. Classic devices (most headphones, older
  keyboards and mice) can't pair.

## Sniffer mode (Kismet / Wireshark)

The AtomS3 captures 2.4 GHz Wi-Fi (hopping channels 1–13, receive only) and BLE advertisements
(passive scan: it never transmits) and streams them over USB serial. On the computer, that stream
becomes two live pcap pipes:

| Pipe | Contents | pcap link type |
|---|---|---|
| `/tmp/atoms3/wifi.pcap` | 802.11 management + data frames with radiotap (channel, signal dBm) | 127 (radiotap) |
| `/tmp/atoms3/ble.pcap` | BLE advertising PDUs (link layer, valid CRC, signal dBm) | 256 (BLE LL with PHDR) |

### The bridges travel with the AtomS3

In sniffer mode the AtomS3 also shows up as a small **read-only USB drive named `ATOMS3`**
carrying a bridge for every OS, so any computer you plug it into has what it needs:

```
ATOMS3/
  README.TXT                      how to start each one
  macOS/AtomS3-Sniffer-mac.zip    the app below (unsigned: System Settings > Privacy & Security > Open Anyway)
  macOS/atoms3-sniff.py           terminal alternative
  Linux/atoms3-sniff.py           python3 /media/$USER/ATOMS3/Linux/atoms3-sniff.py
  Windows/Start-Sniffer.cmd       double-click: runs atoms3-sniff.ps1 and opens Wireshark
  Windows/atoms3-sniff.ps1        COM port -> \\.\pipe\atoms3-wifi and \\.\pipe\atoms3-ble
```

The drive is built into the firmware at build time (`tools/make-drive.py`, run automatically
by PlatformIO) from `tools/` and `mac-app/build/`. Run `mac-app/build-app.sh` before building
the firmware so the drive carries the current Mac app. The firmware has 2 MB of room for the drive.

Windows: Kismet doesn't run natively there, so the Windows bridge feeds Wireshark through
named pipes. It needs only the Windows PowerShell that ships with Windows 10/11 (it compiles a
small C# core on first run). It finds the AtomS3 by USB ID; `-Port COM5`, `-Channel 6`,
`-NoBle`, `-NoWifi` and `-NoWireshark` are available from a terminal.

### On a Mac: AtomS3 Sniffer.app

A native app (no Python) in [`mac-app/`](mac-app/). Build and install it once:

```sh
AtomS3-Lite-Dongle/mac-app/build-app.sh --install    # -> /Applications/AtomS3 Sniffer.app
```

Then drag it from Applications onto the Dock (or, while it runs, right-click its Dock icon →
Options → Keep in Dock). Open it, click the AtomS3 until its LED is cyan, and it connects by itself.

- **Start Kismet** runs Kismet with both pipes as sources and opens the web UI (http://localhost:2501).
  BLE devices are listed under the **BTLE** phy (the "Bluetooth" view is for Classic and stays empty).
  Kismet's `.kismet` log goes to `~/Documents/AtomS3 Captures`, its console log to
  `~/Library/Logs/AtomS3 Sniffer/kismet.log`. Quitting the app stops Kismet.
- **Wireshark: Wi-Fi / BLE** opens a live Wireshark capture on that pipe.
- Channel picker (hop, or lock 1–13), Wi-Fi / BLE on/off, and **Record to files** (timestamped
  `.pcap` files in `~/Documents/AtomS3 Captures`) all work while capturing.
- Kismet, Wireshark and the app run as you; no sudo needed. Kismet must be installed
  (`brew install kismet`), Wireshark from wireshark.org or `brew install --cask wireshark`.

### On Linux (or from a terminal): the helper script

```sh
python3 AtomS3-Lite-Dongle/tools/atoms3-sniff.py          # finds the AtomS3 automatically

# then, in another terminal, Kismet (open http://localhost:2501) ...
kismet -c /tmp/atoms3/wifi.pcap:type=pcapfile,name=AtomS3-WiFi \
       -c /tmp/atoms3/ble.pcap:type=pcapfile,name=AtomS3-BLE
# ... or Wireshark, live
wireshark -k -i /tmp/atoms3/wifi.pcap
```

Helper options: `--channel 6` locks Wi-Fi to one channel (better for following one network),
`--no-ble` / `--no-wifi`, and `--save DIR` writes timestamped `.pcap` files instead of pipes.
It needs only Python 3 (no pyserial). Use either the app or the helper, not both at once:
only one program can hold the AtomS3's serial port. The LED blinks cyan while one is connected.

What to expect / limits:
- **2.4 GHz only**, one channel at a time (250 ms per channel when hopping), like any single-radio sniffer.
- Frames are trimmed to keep USB up with busy channels: management frames to 512 bytes,
  data frames to 128 bytes (headers are always complete). The original length is kept in the pcap.
- BLE: the ESP32-S3 controller hands over decoded advertising reports, not raw radio packets,
  so the firmware rebuilds standard link-layer advertising packets (with a correct CRC).
  It can't tell which advertising channel (37/38/39) a packet arrived on, and doesn't see
  connections or extended advertising.
- Wi-Fi and BLE share one radio, so each gets part of the air time. Turn BLE off for the
  most Wi-Fi coverage.
- Kismet reads the pipes with its standard `pcapfile` source, so it can't control the channel.
  Use the app's channel picker (or the helper's `--channel`) for that.

## Hunter mode (device finder, iPhone friendly)

A standalone Wi-Fi + BLE device finder. Nothing to install: plug the AtomS3 into a phone or
computer, and it shows up as a USB Ethernet adapter. Open **http://192.168.7.1** in a browser.
On an iPhone, Safari → Share → **Add to Home Screen** makes it open like an app.

- The AtomS3 hands out an address (192.168.7.x) by DHCP with **no router and no DNS**, so the
  phone keeps using cellular / Wi-Fi for the internet. Only the web app goes over USB.
- Receive only: Wi-Fi promiscuous mode and a passive BLE scan. It never transmits over the air.

The web app has three tabs:

| Tab | What it does |
|---|---|
| **Devices** | Live list of Wi-Fi access points, Wi-Fi clients and BLE devices with signal, channel, SSID / name, vendor and BLE type (AirTag / Find My, Tile, SmartTag, Google Find Hub, Chipolo, AirPods, iPhone…). Filters: free-text search (MAC fragment like `AA:BB:CC`, SSID, name or vendor; commas mean OR), device type, fixed vs. randomized address, minimum signal, seen within, watchlist only. Tap ☆ to add a device to the watchlist: it then pops an alert (and beeps if sound is on) when it shows up again. |
| **Hunt** | Tap a device to hunt it: large smoothed dBm number, closer/further trend, 60 s graph, optional Geiger-style clicks. **Focus radio** locks Wi-Fi to the target's channel (and pauses BLE), or for a BLE target pauses Wi-Fi so BLE gets all the air time. |
| **Radio** | Wi-Fi and BLE scanning on/off, which channels 1–13 to hop over (a single one = locked; presets for all, 1·6·11, lock 1/6/11) and the time per channel. |

The **LED** follows the hunt target even with the phone locked: dim orange idle, orange blinking
faster as the target gets stronger, dim red when it hasn't been heard for 5 s. **Stop** in the
Hunt tab clears the target. Click the button to go to the next mode (BLE).

Limits: 2.4 GHz only; up to 400 devices in memory (the longest-silent one is forgotten
first); BLE addresses that rotate (phones, AirTags) get a new entry roughly every 15 min.
The AtomS3's antenna isn't directional: walk around and use your body as a shield to find
the direction where the signal rises.

The JSON API behind the page (`/api/devices`, `/api/target`, `/api/radio`, `/api/clear`) is
described at the top of [`main/mode_hunter.c`](main/mode_hunter.c).

## Building and flashing

```sh
cd AtomS3-Lite-Dongle
pio run                                   # build -> dist/AtomS3-Lite-Dongle.bin
pio run -t upload                         # flash
```

Once the firmware is running, USB belongs to the dongle modes, so the board no longer shows
up as a serial port. To flash again, **hold the AtomS3's reset (side) button for about 2 s
until the internal LED turns green**. That's download mode. Then run `pio run -t upload`
and unplug/replug the board afterwards.

## Code layout

| File | Purpose |
|---|---|
| `main/app_main.c` | Boot mode selection (BLE default; RTC memory carries a button-requested switch across the reboot) |
| `main/board.c` | WS2812 LED patterns (RMT), button click / long press |
| `main/usb_personality.c` | USB descriptors (NCM, Bluetooth HCI, serial + drive for the sniffer); starts TinyUSB |
| `main/mode_ble.c` | Bluetooth controller (VHCI) ⇄ USB Bluetooth class bridge |
| `main/mode_wifi.c` | USB-NCM ⇄ Wi-Fi layer-2 bridge, connecting, saved networks |
| `main/portal.c` | Setup hotspot: web page, form handling, captive DNS |
| `main/mode_sniffer.c` | Wi-Fi promiscuous capture + channel hopping, BLE passive scan via raw HCI, USB serial stream |
| `main/msc_drive.c` | Read-only USB drive (mass storage) serving `main/drive.img` in sniffer mode |
| `tools/make-drive.py` | Builds `main/drive.img` (FAT12) with the bridges; `tools/drive.py` runs it before each build |
| `tools/atoms3-sniff.ps1` | Windows bridge (PowerShell + inline C#) for Wireshark |
| `main/mode_hunter.c` | Hunter mode: device table from Wi-Fi / BLE capture, JSON API, LED target indicator |
| `main/hunter.html` | The Hunter web app (embedded in flash, served at `/`) |
| `main/usb_netif.c` | lwIP interface + DHCP server on the USB NCM link (the AtomS3 is 192.168.7.1) |
| `mac-app/` | AtomS3 Sniffer.app (Swift): USB stream → live pcap pipes, Kismet / Wireshark launcher, recording |
| `tools/atoms3-sniff.py` | Command-line helper (Linux/macOS), same pipes |
| `main/settings.c` | Saved Wi-Fi networks in NVS |
