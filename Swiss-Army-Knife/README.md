# Swiss-Army-Knife

Firmware for the **LilyGo T-LoRa Pager** (ESP32-S3) that turns it into whichever USB
dongle you're missing. Plug it into a computer over USB-C, turn the dial to choose a
mode, press the dial, and the computer sees that kind of USB device.

| Mode | The computer sees | macOS | Windows | Linux |
|---|---|---|---|---|
| **Wi-Fi Adapter** | USB Ethernet adapter (CDC-NCM), bridged to Wi-Fi | ✅ built-in driver | ✅ Windows 11 built-in driver (Win10: not supported) | ✅ `cdc_ncm` |
| **BLE Adapter** | USB Bluetooth controller (HCI, class E0/01/01), **BLE only** | ❌ macOS refuses third-party BT adapters | ⚠️ see note | ✅ `btusb` / BlueZ |
| **USB Keyboard** | Standard boot-protocol HID keyboard (US layout) | ✅ | ✅ | ✅ also BIOS/UEFI |
| **Wi-Fi Router** | USB Ethernet adapter on the pager's own 10.0.0.0/24 network (NAT + DNS) | ✅ | ✅ Windows 11 | ✅ `cdc_ncm` (also iPhone/iPad) |
| **Kismet Sniffer** | USB serial port streaming Wi-Fi + BLE captures, plus a read-only `PAGER` drive with the bridge apps | ✅ | ✅ (Wireshark) | ✅ |

USB-C can be unplugged and plugged back in (into the same or another device) at any time
in every mode: the pager keeps running and the new connection just works.

## Controls

Everywhere: **turn the dial** = move, **press the dial** = OK, **hold the dial** (~1 s) = back / leave the mode.

1. Power on: the splash screen appears, then the mode menu (the last-used mode is highlighted).
2. Turn to a mode, press to start it.
3. **Power off:** the last menu entry. The PWR button can only turn the pager *on* (hold it
   ~1 s); turning off is done in software by opening the charger's battery switch. It only
   works on battery, so if USB-C is plugged in the pager asks you to unplug it first.
4. Inside a mode, hold the dial and confirm to return to the menu. (The pager reboots
   back to the menu, because a USB device can't swap identities while it's running.)

### Wi-Fi Adapter

- On entry the pager scans. If a **saved network** is in range it connects automatically.
  Otherwise you get a list of networks: `L` = password protected, `*` = saved.
- Pick a network with the dial and type the password on the keyboard (ENTER to confirm).
  The password is shown as you type, so typos are visible. When typing on the pager:
  - **Capitals:** hold `aA` while typing, or tap `aA` once for just the next letter (tap again to cancel).
  - **Digits and printed symbols:** hold **Space** and press the key (`q`=1 … `p`=0). Tapping Space types a space.
  - **Alt symbols** (`# % & ( ) [ ] { } \ < > ^ ~ `` ` `` |`): hold Alt, or tap Alt for just the next key.
  - A line under the field shows which layer the next key will use.
  `[ Hidden network... ]` lets you type an SSID.
- If the pager ever restarts on its own, the next boot says why (crash, watchdog or low
  battery) and saves a crash report in flash for debugging.
- Once connected, the computer's new Ethernet interface gets an IP address **straight
  from the Wi-Fi router via DHCP**. The pager bridges Ethernet frames, it isn't a NAT
  router. Turn off the computer's own Wi-Fi (or set the service order) to make sure
  traffic uses the pager.
- The status screen shows SSID, signal, USB state, and bytes transferred. Press the dial
  for **Switch network** / **Forget network**. Up to 6 networks are remembered.
- Expect about 5–8 Mbit/s. USB full-speed (12 Mbit/s) is the bottleneck. 2.4 GHz networks only.
- The computer **can't** use this to scan for Wi-Fi itself or show it in the OS Wi-Fi menu.
  There's no standard USB Wi-Fi class, so every real Wi-Fi dongle needs a chip-specific driver.

### Wi-Fi Router

The pager is a small router between USB and Wi-Fi, instead of a bridge:

- Pick the Wi-Fi network exactly as in Wi-Fi Adapter (same saved networks).
- The USB device gets **10.0.0.x** by DHCP, with the pager (**10.0.0.1**) as its gateway and its
  **DNS server**. Traffic is NATed out through the pager's Wi-Fi, so the Wi-Fi network sees only
  the pager, and a firewall that quarantines new devices only has to approve the pager once.
- The pager's DNS server answers names from its **override list** and forwards everything else to
  the upstream server: the Wi-Fi network's DNS (automatic), or one you set (e.g. `1.1.1.1`).
- Press the dial on the status screen → **DNS overrides**: add, edit or delete up to 16 entries.
  - `host.example.com` matches just that name; `*.example.com` matches `example.com` and every
    name under it.
  - The address `0.0.0.0` **blocks** the name.
  - An overridden name answers only A (IPv4) queries; AAAA/HTTPS queries for it get "no records",
    so the device can't sidestep the override over IPv6.
- **Upstream DNS** (same menu): automatic or a custom server.
- The status screen shows the Wi-Fi network and signal, the pager's internet address, the USB
  device's 10.0.0.x address, traffic, and DNS counts (queries / overridden / errors).
- Limits: DNS over UDP only; a device that uses its own encrypted DNS (DNS-over-HTTPS, iCloud
  Private Relay, a VPN) bypasses the pager's DNS. Speed is the same as Wi-Fi Adapter (USB full speed).

### Kismet Sniffer

A port of the AtomS3-Lite-Dongle's sniffer: the same USB ID (`303A:4D13`) and protocol, so the
same bridges work. The pager shows up as a serial port **and** a small read-only USB drive
called `PAGER` holding the bridges for macOS (app + script), Linux (script) and Windows
(Wireshark launcher). See `README.TXT` on that drive.

- Wi-Fi: 802.11 management + data frames, channels 1–13, hopping every 250 ms.
- BLE: advertisements (passive scan; the pager never transmits).
- **Turn the dial** to lock a channel (the first turn locks the channel it's listening on),
  **press** to hop again. **W** / **B** toggle Wi-Fi / BLE capture. A bridge can do the same.
- The screen shows whether a bridge is connected, the channel, frame counts and drops.

The drive image is generated at build time (`tools/make-drive.py`) from the bridge sources in
`../AtomS3-Lite-Dongle` (`tools/atoms3-sniff.py`, `tools/atoms3-sniff.ps1` and
`mac-app/build/AtomS3 Sniffer.app`).

### BLE Adapter

- Linux: `bluetoothctl list` shows a new controller. `bluetoothctl scan le`, `btmgmt info`
  and normal BLE apps all work.
- The ESP32-S3 radio is **Bluetooth LE only**. Classic devices (most headphones, older
  keyboards and mice) won't pair.
- **Windows note:** Windows binds its generic Bluetooth radio driver to this device class.
  Windows has historically expected dual-mode (Classic+LE) radios, so an LE-only
  controller may show up with an error. Linux is the reliable target for this mode.

### USB Keyboard

Basic typing works as labelled. `aA` (SHIFT) is a held Shift. Extra layers:

| Keys | Sends |
|---|---|
| hold **Space** + key | the symbol printed on the key: `1`–`0`, `* / + - = : ' " @`, `_ $ ; ? ! , .` |
| tap **Space** | space |
| **Alt** + q w e r t y u i o p | `# % & ( ) [ ] { } \` |
| **Alt** + a s d f g h | `< > ^ ~ `` ` `` |` |
| **Alt** + z / x | Esc / Tab |
| **Alt** + m, or **Alt** + Backspace | Delete |
| **Alt** + j / k | Home / End |
| **Alt** + l / **Alt** + Enter | Page Up / Page Down |
| **Alt** + c / v / b | the *next* key is sent with Ctrl / Alt / GUI (Windows or Cmd key) |
| **Alt** + n | Ctrl+Alt+Delete |
| **Alt** + Shift + q…p, a, s | F1…F10, F11, F12 |
| dial turn | Down / Up arrow (hold Alt: Right / Left) |
| dial press | Enter |

The extra Alt-layer symbols (`#`, `%`, `(`, …) also work when typing a Wi-Fi password.
Keycodes assume the computer uses a **US keyboard layout**.

## Building

Uses PlatformIO with ESP-IDF 5.5 (pioarduino platform, pinned in `platformio.ini`).

```sh
cd Swiss-Army-Knife
pio run                 # build -> dist/Swiss-Army-Knife.bin
pio run -t upload       # flash over USB-C (standalone install)
pio device monitor      # serial log (only while the mode menu is showing)
```

### Flashing and recovery

- While the **mode menu** is on screen, the USB-C port is the chip's built-in
  USB-Serial/JTAG, so `pio run -t upload` works directly.
- Once a mode has started, USB belongs to that mode. To flash, either hold the dial in
  the mode to go back to the menu, or **hold BOOT while pressing RST** (ROM download mode).

## Installing with an SD-card firmware loader (Launcher)

This firmware is a normal ESP-IDF app image with no PSRAM requirement and only a standard
`nvs` partition, so it runs from a multi-firmware SD loader such as
[bmorcelli/Launcher](https://github.com/bmorcelli/Launcher), which supports the T-LoRa Pager:

1. Install Launcher on the pager (see its README / web flasher).
2. Copy `dist/Swiss-Army-Knife.bin` to the SD card.
3. In Launcher, choose *SD* and pick `Swiss-Army-Knife.bin`.
4. To get back to Launcher, press **RST**. Launcher's boot screen gives you a moment to
   enter it (on the pager, hold the **dial button**).

Saved Wi-Fi networks and the last mode live in the `nvs` partition, so they survive
switching between firmwares.

## Code layout

| File | Purpose |
|---|---|
| `main/app_main.c` | Splash, mode menu, About screen, leaving modes |
| `main/board.c` | Pins, XL9555 power rails, TCA8418 keyboard, rotary encoder (ISR state machine), dial button |
| `main/display.c` | ST7796 driver (esp_lcd SPI) and text drawing. No framebuffer, so RAM stays free for the radios |
| `main/ui.c` | Dial-driven menu, text input, confirm and message widgets |
| `main/keymap.c` | Keyboard layers (base / Space-symbol / Alt) |
| `main/usb_personality.c` | USB descriptors for each mode; starts TinyUSB |
| `main/mode_wifi.c` | Wi-Fi scan/connect UI, USB-NCM ⇄ Wi-Fi layer-2 bridge; Wi-Fi Router screens and DNS override editor |
| `main/router.c` | Wi-Fi Router: USB netif 10.0.0.1/24, DHCP server, NAT, DNS server with overrides |
| `main/mode_sniffer.c` | Kismet Sniffer: Wi-Fi promiscuous + BLE scan → framed records over CDC-ACM |
| `main/msc_drive.c` | Read-only USB drive (SCSI/bulk-only) serving the embedded `drive.img` |
| `tools/make-drive.py` | Builds `main/drive.img` (FAT12, label `PAGER`) with the bridge apps |
| `main/mode_ble.c` | BT controller VHCI ⇄ TinyUSB BTH bridge |
| `main/mode_hid.c` | HID keyboard mapping and reports |
| `main/settings.c` | NVS: last mode, saved Wi-Fi networks, DNS overrides, upstream DNS |

Hardware details (pin map, ST7796 init sequence, keyboard matrix) come from LilyGo's
official [LilyGoLib](https://github.com/Xinyuan-LilyGO/LilyGoLib) and the
`lilygo_tlora_pager` variant in arduino-esp32.

## Status / things to check on real hardware

This firmware builds cleanly but has **not yet been run on a pager**. Things to check first:

- **Display orientation:** if the image is upside down, change `DISP_MADCTL` in
  `main/display.c` from `0xE8` to `0x28`.
- **Dial direction:** if turning feels inverted, swap `PIN_ROT_A` / `PIN_ROT_B` in `main/board.h`.
- **Keyboard map:** key positions follow LilyGoLib's matrix. Check Enter, Backspace, Alt and Shift.
- **Windows support** for the LE-only Bluetooth adapter.
