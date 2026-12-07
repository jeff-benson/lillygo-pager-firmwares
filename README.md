# LilyGo T-LoRa Pager firmwares

Custom ESP32-S3 firmwares, mainly for the LilyGo T-LoRa Pager. Each firmware lives in its
own folder and builds on its own. Pager firmwares produce an app image you can load from
the SD card with a multi-firmware loader such as [Launcher](https://github.com/bmorcelli/Launcher).

| Firmware | Board | What it does |
|---|---|---|
| [Swiss-Army-Knife](Swiss-Army-Knife/) | T-LoRa Pager | Turns the pager into a USB Wi-Fi adapter (USB Ethernet), USB Bluetooth LE adapter, or USB keyboard, picked with the dial |
| [AtomS3-Lite-Dongle](AtomS3-Lite-Dongle/) | M5Stack AtomS3 Lite | Pocket USB BLE adapter, USB Wi-Fi adapter, Wi-Fi/BLE sniffer for Kismet and Wireshark, or Wi-Fi/BLE device hunter with a web app for iPhone (button cycles modes) |
