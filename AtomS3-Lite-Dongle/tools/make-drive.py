#!/usr/bin/env python3
"""Build main/drive.img: the read-only "ATOMS3" USB drive shown in sniffer mode.

A FAT12 volume (2 MB, no partition table, long file names) holding the bridge app and
scripts for each OS. Only the used part of the volume is written; the firmware
(main/msc_drive.c) returns zeros for the rest. Standard library only.

    python3 tools/make-drive.py            # run automatically by PlatformIO before a build
"""
import io
import os
import struct
import sys
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OUT = os.path.join(ROOT, "main", "drive.img")
LABEL = b"ATOMS3     "   # 11-byte FAT volume label (the pager build overrides OUT, LABEL, README)

SECTOR = 512
TOTAL_SECTORS = 4096          # must match TOTAL_SECTORS in main/msc_drive.c
SPC = 2                       # sectors per cluster (1 KB clusters)
RESERVED = 1
NFATS = 2
ROOT_ENTRIES = 64
FAT_SECTORS = 6
ROOT_SECTORS = ROOT_ENTRIES * 32 // SECTOR
DATA_START = RESERVED + NFATS * FAT_SECTORS + ROOT_SECTORS
CLUSTERS = (TOTAL_SECTORS - DATA_START) // SPC
CLUSTER_BYTES = SPC * SECTOR
assert CLUSTERS < 4085 and (CLUSTERS + 2) * 3 // 2 <= FAT_SECTORS * SECTOR, "FAT12 geometry"

README = """AtomS3 sniffer - bridge apps
============================

In sniffer mode (cyan LED) the AtomS3 is a USB serial port streaming captured
2.4 GHz Wi-Fi frames and BLE advertisements. A small "bridge" turns that stream
into live pcap pipes for Kismet or Wireshark. Pick the one for this computer.
Only one bridge can use the AtomS3 at a time. The LED blinks cyan while one is
connected.

macOS
-----
  macOS/AtomS3-Sniffer-mac.zip   Menu-free app: double-click the zip, drag
                                 "AtomS3 Sniffer" to Applications, open it.
                                 It starts Kismet / Wireshark for you.
                                 First launch: it's unsigned, so if macOS
                                 refuses, open System Settings > Privacy &
                                 Security and click "Open Anyway".
  macOS/atoms3-sniff.py          Terminal alternative (needs python3):
                                 python3 /Volumes/ATOMS3/macOS/atoms3-sniff.py

Linux
-----
  python3 /media/$USER/ATOMS3/Linux/atoms3-sniff.py
  (if it can't open /dev/ttyACM*, add yourself to the "dialout" group or use sudo)
  Then, in another terminal:
    kismet -c /tmp/atoms3/wifi.pcap:type=pcapfile,name=AtomS3-WiFi \\
           -c /tmp/atoms3/ble.pcap:type=pcapfile,name=AtomS3-BLE
  or: wireshark -k -i /tmp/atoms3/wifi.pcap
  Options: --channel 6, --no-ble, --no-wifi, --save DIR

Windows (Wireshark; Kismet doesn't run natively on Windows)
-------
  Double-click Windows/Start-Sniffer.cmd
  It finds the AtomS3's COM port, creates the pipes \\\\.\\pipe\\atoms3-wifi and
  \\\\.\\pipe\\atoms3-ble and starts Wireshark on them. Options, from a terminal:
    powershell -ExecutionPolicy Bypass -File atoms3-sniff.ps1 -Channel 6 -NoBle

Modes (click the button to move on; unplugging returns to Hunter):
  Hunter (orange) -> BLE adapter (blue) -> Wi-Fi adapter (blinking)
  -> Sniffer (cyan) -> Hunter
"""

START_CMD = (
    "@echo off\r\n"
    "rem Starts the AtomS3 Wireshark bridge. Keep this window open while capturing.\r\n"
    "powershell -NoProfile -ExecutionPolicy Bypass -File \"%~dp0atoms3-sniff.ps1\" %*\r\n"
    "pause\r\n"
)


def read(path):
    with open(path, "rb") as f:
        return f.read()


def mac_app_zip():
    """Zip of "AtomS3 Sniffer.app" from mac-app/build (built by mac-app/build-app.sh)."""
    app = os.path.join(ROOT, "mac-app", "build", "AtomS3 Sniffer.app")
    if not os.path.isdir(app):
        return None
    buf = io.BytesIO()
    base = os.path.dirname(app)
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for dirpath, dirnames, filenames in sorted(os.walk(app)):
            dirnames.sort()
            for name in sorted(filenames):
                full = os.path.join(dirpath, name)
                arc = os.path.relpath(full, base)
                info = zipfile.ZipInfo(arc, time.localtime(os.path.getmtime(full))[:6])
                info.compress_type = zipfile.ZIP_DEFLATED
                # Keep the executable bit (Unix mode in the high 16 bits).
                info.external_attr = (os.stat(full).st_mode & 0xFFFF) << 16
                info.create_system = 3
                z.writestr(info, read(full))
    return buf.getvalue()


def tree():
    py = read(os.path.join(HERE, "atoms3-sniff.py"))
    ps1 = read(os.path.join(HERE, "atoms3-sniff.ps1"))
    mac = {"atoms3-sniff.py": py}
    z = mac_app_zip()
    if z:
        mac["AtomS3-Sniffer-mac.zip"] = z
    else:
        print("make-drive: mac-app/build/AtomS3 Sniffer.app not found (run mac-app/build-app.sh); "
              "the drive will have only the macOS terminal script", file=sys.stderr)
    return {
        "README.TXT": README.replace("\n", "\r\n").encode(),
        "macOS": mac,
        "Linux": {"atoms3-sniff.py": py},
        "Windows": {"Start-Sniffer.cmd": START_CMD.encode(), "atoms3-sniff.ps1": ps1},
    }


# --------------------------------------------------------------------------- FAT12
class Volume:
    def __init__(self):
        self.img = bytearray(TOTAL_SECTORS * SECTOR)
        self.fat = [0] * (CLUSTERS + 2)
        self.fat[0], self.fat[1] = 0xFF8, 0xFFF
        self.next_cluster = 2
        t = time.localtime()
        self.fdate = ((t.tm_year - 1980) << 9) | (t.tm_mon << 5) | t.tm_mday
        self.ftime = (t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec // 2)

    def alloc(self, nbytes):
        n = max(1, -(-nbytes // CLUSTER_BYTES))
        first = self.next_cluster
        if first + n > CLUSTERS + 2:
            sys.exit("make-drive: content doesn't fit on the %d KB drive" % (TOTAL_SECTORS * SECTOR // 1024))
        for c in range(first, first + n):
            self.fat[c] = c + 1
        self.fat[first + n - 1] = 0xFFF
        self.next_cluster += n
        return first

    def cluster_offset(self, c):
        return (DATA_START + (c - 2) * SPC) * SECTOR

    def write_file(self, data):
        if not data:
            return 0
        c = self.alloc(len(data))
        off = self.cluster_offset(c)
        self.img[off:off + len(data)] = data
        return c

    def entry(self, short11, attr, cluster, size):
        return struct.pack("<11sBBBHHHHHHHI", short11, attr, 0, 0, self.ftime, self.fdate, self.fdate,
                           0, self.ftime, self.fdate, cluster, size)

    def write_dir(self, items, parent_cluster, is_root):
        """items: name -> bytes or dict. Returns the cluster of this directory (0 for root)."""
        entries = []
        if is_root:
            label = LABEL
            entries.append(self.entry(label, 0x08, 0, 0))
        used = set()
        children = []
        for name, content in items.items():
            short = short_name(name, used)
            is_dir = isinstance(content, dict)
            if is_dir:
                cluster = None   # filled in after we know our own cluster
            else:
                cluster = self.write_file(content)
            children.append((name, short, is_dir, content, cluster))

        need = (len(entries) + sum(1 + len(lfn_entries(n, s)) for n, s, *_ in children) + (0 if is_root else 2)) * 32
        if is_root:
            assert need <= ROOT_ENTRIES * 32, "too many root entries"
            my_cluster = 0
        else:
            assert need <= CLUSTER_BYTES, "directory too large"
            my_cluster = self.alloc(CLUSTER_BYTES)
            entries.insert(0, self.entry(b".          ", 0x10, my_cluster, 0))
            entries.insert(1, self.entry(b"..         ", 0x10, parent_cluster, 0))

        for name, short, is_dir, content, cluster in children:
            if is_dir:
                cluster = self.write_dir(content, my_cluster, False)
                attr, size = 0x10, 0
            else:
                attr, size = 0x01 | 0x20, len(content)    # read-only, archive
            entries.extend(lfn_entries(name, short))
            entries.append(self.entry(short, attr, cluster, size))

        raw = b"".join(entries)
        if is_root:
            off = (RESERVED + NFATS * FAT_SECTORS) * SECTOR
        else:
            off = self.cluster_offset(my_cluster)
        self.img[off:off + len(raw)] = raw
        return my_cluster

    def finish(self):
        bs = bytearray(SECTOR)
        bs[0:3] = b"\xEB\x3C\x90"
        bs[3:11] = b"MSWIN4.1"
        struct.pack_into("<HBHBHHBHHHII", bs, 11, SECTOR, SPC, RESERVED, NFATS, ROOT_ENTRIES, TOTAL_SECTORS,
                         0xF8, FAT_SECTORS, 32, 64, 0, 0)
        struct.pack_into("<BBBI11s8s", bs, 36, 0x80, 0, 0x29, 0x41533301, LABEL, b"FAT12   ")
        bs[510:512] = b"\x55\xAA"
        self.img[0:SECTOR] = bs

        fat = bytearray(FAT_SECTORS * SECTOR)
        for n, v in enumerate(self.fat):
            o = n * 3 // 2
            if n & 1:
                fat[o] = (fat[o] & 0x0F) | ((v << 4) & 0xF0)
                fat[o + 1] = (v >> 4) & 0xFF
            else:
                fat[o] = v & 0xFF
                fat[o + 1] = (fat[o + 1] & 0xF0) | ((v >> 8) & 0x0F)
        for i in range(NFATS):
            off = (RESERVED + i * FAT_SECTORS) * SECTOR
            self.img[off:off + len(fat)] = fat

        used = self.cluster_offset(self.next_cluster)
        return bytes(self.img[:used])


def short_name(name, used):
    """8.3 alias. Names that already are valid upper-case 8.3 are kept as is."""
    base, _, ext = name.rpartition(".") if "." in name else (name, "", "")
    ok = lambda s: "".join(ch for ch in s.upper() if ch.isalnum() or ch in "_-")
    if name == name.upper() and len(base) <= 8 and len(ext) <= 3 and ok(base) == base and ok(ext) == ext:
        short = base.ljust(8) + ext.ljust(3)
    else:
        b, e = ok(base), ok(ext)[:3]
        for i in range(1, 100):
            tail = "~%d" % i
            short = (b[:8 - len(tail)] + tail).ljust(8) + e.ljust(3)
            if short not in used:
                break
    used.add(short)
    return short.encode("ascii")


def lfn_entries(name, short11):
    b, e = short11[:8].decode().rstrip(), short11[8:].decode().rstrip()
    if b + ("." + e if e else "") == name:
        return []          # the 8.3 name is the real name: no long-name entries needed
    csum = 0
    for b in short11:
        csum = (((csum & 1) << 7) + (csum >> 1) + b) & 0xFF
    units = list(name.encode("utf-16-le"))
    chars = [units[i] | (units[i + 1] << 8) for i in range(0, len(units), 2)]
    parts = [chars[i:i + 13] for i in range(0, len(chars), 13)]
    out = []
    for seq, part in enumerate(parts, 1):
        if len(part) < 13:
            part = part + [0x0000] + [0xFFFF] * (12 - len(part))
        order = seq | (0x40 if seq == len(parts) else 0)
        e = struct.pack("<B5HBBB6HH2H", order, *part[0:5], 0x0F, 0, csum, *part[5:11], 0, *part[11:13])
        out.append(e)
    return list(reversed(out))


def main():
    vol = Volume()
    vol.write_dir(tree(), 0, True)
    img = vol.finish()
    old = read(OUT) if os.path.exists(OUT) else None
    # Same content apart from timestamps? Keep the old file so the firmware doesn't rebuild.
    if old is not None and len(old) == len(img) and strip_times(old) == strip_times(img):
        return
    with open(OUT, "wb") as f:
        f.write(img)
    print("make-drive: %s (%d KB used of %d KB)" % (os.path.relpath(OUT, ROOT), len(img) // 1024,
                                                     TOTAL_SECTORS * SECTOR // 1024))


def strip_times(img):
    """The image with directory timestamps zeroed, for change detection."""
    b = bytearray(img)
    starts = [(RESERVED + NFATS * FAT_SECTORS) * SECTOR]
    # Directory clusters are small; just scan every 32-byte slot that looks like a dir entry.
    for off in range(starts[0], len(b), 32):
        if off + 32 <= len(b) and b[off + 11] in (0x08, 0x10, 0x21, 0x01, 0x20) and b[off] not in (0, 0xE5):
            b[off + 14:off + 20] = b"\0" * 6
            b[off + 22:off + 26] = b"\0" * 4
    return bytes(b)


if __name__ == "__main__":
    main()
