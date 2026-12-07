#!/usr/bin/env python3
"""Build main/drive.img: the read-only "PAGER" USB drive shown in Kismet Sniffer mode.

The pager's sniffer speaks exactly the AtomS3 sniffer protocol (same USB ID 303A:4D13),
so it carries the same bridge app and scripts. They live in ../AtomS3-Lite-Dongle; this
reuses that project's FAT12 generator with the pager's label and README.

    python3 tools/make-drive.py            # run automatically by PlatformIO before a build
"""
import importlib.util
import os

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ATOM_GEN = os.path.join(ROOT, "..", "AtomS3-Lite-Dongle", "tools", "make-drive.py")

README = """LilyGo Pager sniffer - bridge apps
==================================

In Kismet Sniffer mode the pager is a USB serial port streaming captured
2.4 GHz Wi-Fi frames and BLE advertisements. A small "bridge" turns that stream
into live pcap pipes for Kismet or Wireshark. Pick the one for this computer.
Only one bridge can use the pager at a time. The pager screen shows
"Bridge connected" while one is.

The pager uses the same protocol and USB ID as the AtomS3 sniffer, so the
bridges below say "AtomS3" in places: they work with either device.

macOS
-----
  macOS/AtomS3-Sniffer-mac.zip   Double-click the zip, drag "AtomS3 Sniffer"
                                 to Applications, open it. It starts Kismet /
                                 Wireshark for you. First launch: it's
                                 unsigned, so if macOS refuses, open System
                                 Settings > Privacy & Security, "Open Anyway".
  macOS/atoms3-sniff.py          Terminal alternative (needs python3):
                                 python3 /Volumes/PAGER/macOS/atoms3-sniff.py

Linux
-----
  python3 /media/$USER/PAGER/Linux/atoms3-sniff.py
  (if it can't open /dev/ttyACM*, add yourself to the "dialout" group or use sudo)
  Then, in another terminal:
    kismet -c /tmp/atoms3/wifi.pcap:type=pcapfile,name=Pager-WiFi \\
           -c /tmp/atoms3/ble.pcap:type=pcapfile,name=Pager-BLE
  or: wireshark -k -i /tmp/atoms3/wifi.pcap
  Options: --channel 6, --no-ble, --no-wifi, --save DIR

Windows (Wireshark; Kismet doesn't run natively on Windows)
-------
  Double-click Windows/Start-Sniffer.cmd
  It finds the pager's COM port, creates the pipes \\\\.\\pipe\\atoms3-wifi and
  \\\\.\\pipe\\atoms3-ble and starts Wireshark on them. Options, from a terminal:
    powershell -ExecutionPolicy Bypass -File atoms3-sniff.ps1 -Channel 6 -NoBle

On the pager: turn the dial to lock a channel (press for hopping again),
hold the dial to leave the mode.
"""

spec = importlib.util.spec_from_file_location("atom_make_drive", ATOM_GEN)
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)
gen.ROOT = os.path.dirname(os.path.dirname(os.path.abspath(ATOM_GEN)))   # bridge sources
gen.OUT = os.path.join(ROOT, "main", "drive.img")
gen.LABEL = b"PAGER      "
gen.README = README

if __name__ == "__main__":
    gen.main()
