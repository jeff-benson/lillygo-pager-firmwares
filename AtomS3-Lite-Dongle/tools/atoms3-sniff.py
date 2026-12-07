#!/usr/bin/env python3
"""Bridge the AtomS3 sniffer mode to Kismet / Wireshark.

The AtomS3 (in sniffer mode, cyan LED) is a USB serial port streaming captured
Wi-Fi frames and BLE advertisements. This script turns that stream into two live
pcap streams, served as named pipes (FIFOs):

    <dir>/wifi.pcap   802.11 + radiotap   (LINKTYPE_IEEE802_11_RADIOTAP, 127)
    <dir>/ble.pcap    BLE link layer      (LINKTYPE_BLUETOOTH_LE_LL_WITH_PHDR, 256)

Kismet:
    kismet -c /tmp/atoms3/wifi.pcap:type=pcapfile,name=AtomS3-WiFi \\
           -c /tmp/atoms3/ble.pcap:type=pcapfile,name=AtomS3-BLE
Wireshark:
    wireshark -k -i /tmp/atoms3/wifi.pcap

With --save DIR, it writes ordinary .pcap files instead of pipes.

Standard library only (no pyserial needed). macOS and Linux.
"""

import argparse
import errno
import glob
import json
import os
import queue
import re
import select
import stat
import struct
import subprocess
import sys
import termios
import threading
import time
import tty

VID, PID = 0x303A, 0x4D13
LINKTYPE_RADIOTAP = 127
LINKTYPE_BTLE_PHDR = 256
REC_WIFI, REC_BLE, REC_STATUS = 1, 2, 3
MAGIC = b"\xa5\x5a"
HDR = struct.Struct("<2sBBHH")   # magic, type, reserved, len, orig_len


# --------------------------------------------------------------------------- port discovery
def find_port():
    # pyserial, if installed, knows VID/PID on every OS.
    try:
        from serial.tools import list_ports  # type: ignore

        for p in list_ports.comports():
            if p.vid == VID and p.pid == PID:
                return p.device
    except ImportError:
        pass
    # macOS without pyserial: ask the IORegistry which callout device belongs to our PID.
    if sys.platform == "darwin":
        try:
            out = subprocess.run(["ioreg", "-r", "-c", "IOUSBHostDevice", "-l", "-w0"],
                                 capture_output=True, text=True, timeout=10).stdout
            # One block per top-level USB device (column 0), including all of its
            # children: the serial port lives several levels below the device node.
            for block in re.split(r"(?m)^\+-o ", out)[1:]:
                if f'"idProduct" = {PID}' in block and f'"idVendor" = {VID}' in block:
                    m = re.search(r'"IOCalloutDevice" = "([^"]+)"', block)
                    if m:
                        return m.group(1)
        except (OSError, subprocess.SubprocessError):
            pass
    # Linux without pyserial: sysfs.
    for tty_dir in glob.glob("/sys/class/tty/ttyACM*"):
        dev = os.path.realpath(os.path.join(tty_dir, "device"))
        for up in (dev, os.path.dirname(dev)):
            try:
                v = open(os.path.join(up, "..", "idVendor")).read().strip()
                p = open(os.path.join(up, "..", "idProduct")).read().strip()
            except OSError:
                continue
            if int(v, 16) == VID and int(p, 16) == PID:
                return "/dev/" + os.path.basename(tty_dir)
    return None


def open_serial(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    tty.setraw(fd)
    attrs = termios.tcgetattr(fd)
    attrs[2] |= termios.CLOCAL | termios.CREAD
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd   # opening asserts DTR, which tells the AtomS3 to start streaming


# --------------------------------------------------------------------------- pcap outputs
def pcap_global_header(linktype):
    return struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, linktype)


def pcap_record(data, orig_len):
    t = time.time()
    sec = int(t)
    return struct.pack("<IIII", sec, int((t - sec) * 1e6), len(data), max(orig_len, len(data))) + data


class Output(threading.Thread):
    """One pcap stream: a FIFO served to whoever opens it (re-served after they close),
    or a regular file."""

    def __init__(self, path, linktype, fifo):
        super().__init__(daemon=True)
        self.path, self.linktype, self.fifo = path, linktype, fifo
        self.q = queue.Queue(maxsize=4096)
        self.reader_attached = False
        self.packets = 0

    def put(self, data, orig_len):
        if self.fifo and not self.reader_attached:
            return   # nobody listening yet
        try:
            self.q.put_nowait(pcap_record(data, orig_len))
        except queue.Full:
            pass

    def run(self):
        while True:
            try:
                with open(self.path, "wb", buffering=0) as f:   # blocks until a reader opens a FIFO
                    if self.fifo:
                        time.sleep(0.3)   # Wireshark/tshark probe the pipe first; let that come and go
                    f.write(pcap_global_header(self.linktype))
                    self.reader_attached = True
                    while True:
                        rec = self.q.get()
                        f.write(rec)
                        self.packets += 1
            except BrokenPipeError:
                pass   # reader went away; wait for the next one
            except OSError as e:
                if e.errno not in (errno.EPIPE,):
                    print(f"\n{self.path}: {e}", file=sys.stderr)
                    time.sleep(1)
            self.reader_attached = False
            with self.q.mutex:
                self.q.queue.clear()
            if not self.fifo:
                return


def make_fifo(path):
    if os.path.exists(path):
        if stat.S_ISFIFO(os.stat(path).st_mode):
            return
        os.remove(path)
    os.mkfifo(path, 0o644)


# --------------------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="serial port (default: auto-detect the AtomS3 sniffer)")
    ap.add_argument("--dir", default="/tmp/atoms3", help="where to create the pcap pipes (default /tmp/atoms3)")
    ap.add_argument("--save", metavar="DIR", help="write regular pcap files into DIR instead of pipes")
    ap.add_argument("--channel", type=int, choices=range(1, 14), metavar="1-13",
                    help="lock Wi-Fi to one channel (default: hop 1-13)")
    ap.add_argument("--no-wifi", action="store_true", help="BLE only")
    ap.add_argument("--no-ble", action="store_true", help="Wi-Fi only")
    args = ap.parse_args()

    port = args.port or find_port()
    if not port:
        sys.exit("AtomS3 sniffer not found. Click the AtomS3 button until the LED is cyan "
                 "(Hunter orange -> BLE blue -> Wi-Fi blinking -> sniffer cyan), or pass --port.")

    out_dir = args.save or args.dir
    os.makedirs(out_dir, exist_ok=True)
    fifo = not args.save
    suffix = time.strftime("-%Y%m%d-%H%M%S") if args.save else ""
    wifi_path = os.path.join(out_dir, f"wifi{suffix}.pcap")
    ble_path = os.path.join(out_dir, f"ble{suffix}.pcap")
    outputs = {}
    if not args.no_wifi:
        outputs[REC_WIFI] = Output(wifi_path, LINKTYPE_RADIOTAP, fifo)
    if not args.no_ble:
        outputs[REC_BLE] = Output(ble_path, LINKTYPE_BTLE_PHDR, fifo)
    for o in outputs.values():
        if fifo:
            make_fifo(o.path)
        o.start()

    fd = open_serial(port)
    cmds = ["chan %d" % args.channel if args.channel else "hop",
            "wifi off" if args.no_wifi else "wifi on",
            "ble off" if args.no_ble else "ble on"]
    os.write(fd, ("\n".join(cmds) + "\n").encode())

    print(f"AtomS3 sniffer on {port}")
    if fifo:
        srcs = []
        if REC_WIFI in outputs:
            srcs.append(f"-c {wifi_path}:type=pcapfile,name=AtomS3-WiFi")
        if REC_BLE in outputs:
            srcs.append(f"-c {ble_path}:type=pcapfile,name=AtomS3-BLE")
        print("\nKismet:     kismet " + " ".join(srcs))
        if REC_WIFI in outputs:
            print(f"Wireshark:  wireshark -k -i {wifi_path}")
        if REC_BLE in outputs:
            print(f"            wireshark -k -i {ble_path}")
        print("\nPackets flow once a reader opens a pipe. Ctrl+C to stop.\n")
    else:
        print(f"Saving to {', '.join(o.path for o in outputs.values())}. Ctrl+C to stop.\n")

    buf = bytearray()
    last_print = 0.0
    status = {}
    try:
        while True:
            r, _, _ = select.select([fd], [], [], 1.0)
            if r:
                try:
                    chunk = os.read(fd, 65536)
                except OSError as e:
                    sys.exit(f"\nSerial port error: {e} (was the AtomS3 unplugged or switched mode?)")
                if not chunk:
                    sys.exit("\nSerial port closed.")
                buf += chunk
            while True:
                i = buf.find(MAGIC)
                if i < 0:
                    del buf[:-1]
                    break
                if i:
                    del buf[:i]
                if len(buf) < HDR.size:
                    break
                _, rtype, _, length, orig = HDR.unpack_from(buf)
                if length > 4096:          # corrupt header; resync
                    del buf[:2]
                    continue
                if len(buf) < HDR.size + length:
                    break
                payload = bytes(buf[HDR.size:HDR.size + length])
                del buf[:HDR.size + length]
                if rtype in outputs:
                    outputs[rtype].put(payload, orig)
                elif rtype == REC_STATUS:
                    try:
                        status = json.loads(payload)
                    except ValueError:
                        pass
            now = time.time()
            if now - last_print >= 1.0 and status:
                last_print = now
                ch = f"ch {status.get('ch')}" + (" (hopping)" if status.get("hop") else " (locked)")
                parts = [ch, f"wifi {status.get('wifi', 0)}", f"ble {status.get('ble', 0)}"]
                if status.get("drop"):
                    parts.append(f"dropped {status['drop']}")
                for t, o in outputs.items():
                    name = "wifi" if t == REC_WIFI else "ble"
                    parts.append(f"{name}->pcap {o.packets}" + ("" if o.reader_attached or not fifo else " (no reader)"))
                sys.stdout.write("\r" + "  ".join(parts) + "    ")
                sys.stdout.flush()
    except KeyboardInterrupt:
        print("\nStopped.")
    finally:
        os.close(fd)


if __name__ == "__main__":
    main()
