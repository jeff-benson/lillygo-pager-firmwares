// The AtomS3 sniffer <-> pcap bridge: finds the board over IOKit, reads its USB serial
// stream, and serves live pcap pipes (and optional recordings).
//
// Stream format from the firmware (little endian):
//   0xA5 0x5A  type(u8)  reserved(u8)  len(u16)  orig_len(u16)  payload[len]
//   type 1 = 802.11 radiotap, 2 = BLE LL with PHDR, 3 = status JSON

import Darwin
import Foundation
import IOKit

let kSnifferVID = 0x303A
let kSnifferPID = 0x4D13
let kPipeDir = "/tmp/atoms3"
let kWifiPipe = kPipeDir + "/wifi.pcap"
let kBlePipe = kPipeDir + "/ble.pcap"

private let LINKTYPE_RADIOTAP: UInt32 = 127
private let LINKTYPE_BTLE_PHDR: UInt32 = 256
private let REC_WIFI: UInt8 = 1, REC_BLE: UInt8 = 2, REC_STATUS: UInt8 = 3

// MARK: - pcap helpers

private func le16(_ v: UInt16) -> [UInt8] { [UInt8(v & 0xFF), UInt8(v >> 8)] }
private func le32(_ v: UInt32) -> [UInt8] { [UInt8(v & 0xFF), UInt8((v >> 8) & 0xFF), UInt8((v >> 16) & 0xFF), UInt8(v >> 24)] }

func pcapGlobalHeader(_ linktype: UInt32) -> [UInt8] {
    le32(0xA1B2_C3D4) + le16(2) + le16(4) + le32(0) + le32(0) + le32(65535) + le32(linktype)
}

func pcapRecord(_ payload: ArraySlice<UInt8>, origLen: Int) -> [UInt8] {
    var tv = timeval()
    gettimeofday(&tv, nil)
    let incl = UInt32(payload.count)
    let orig = UInt32(max(origLen, payload.count))
    return le32(UInt32(tv.tv_sec)) + le32(UInt32(tv.tv_usec)) + le32(incl) + le32(orig) + Array(payload)
}

private func writeAll(_ fd: Int32, _ bytes: [UInt8]) -> Bool {
    var off = 0
    while off < bytes.count {
        let n = bytes.withUnsafeBytes { write(fd, $0.baseAddress! + off, bytes.count - off) }
        if n < 0 {
            if errno == EINTR { continue }
            return false
        }
        off += n
    }
    return true
}

let debugOn = getenv("ATOMS3_DEBUG") != nil
func dbg(_ s: String) { if debugOn { FileHandle.standardError.write(Data("[\(Date().timeIntervalSince1970)] \(s)\n".utf8)) } }

// MARK: - Live pipe (FIFO) served to Kismet / Wireshark

final class PipeOutput {
    let path: String
    let linktype: UInt32
    private let lock = NSLock()
    private var queue: [[UInt8]] = []
    private let signal = DispatchSemaphore(value: 0)
    private var _attached = false
    private var _written = 0

    var attached: Bool { lock.lock(); defer { lock.unlock() }; return _attached }
    var written: Int { lock.lock(); defer { lock.unlock() }; return _written }

    init(path: String, linktype: UInt32) {
        self.path = path
        self.linktype = linktype
    }

    func start() {
        // Always start from a fresh FIFO: a reader still attached to an old one (e.g. a Kismet
        // capture helper left over from an earlier run) would otherwise swallow the stream.
        unlink(path)
        mkfifo(path, 0o644)
        let t = Thread { [weak self] in self?.run() }
        t.name = "pipe " + path
        t.start()
    }

    func put(_ record: [UInt8]) {
        lock.lock()
        guard _attached, queue.count < 4096 else { lock.unlock(); return }
        queue.append(record)
        lock.unlock()
        signal.signal()
    }

    private func run() {
        while true {
            let fd = open(path, O_WRONLY)   // blocks until a reader (Kismet/Wireshark) opens it
            if fd < 0 {
                sleep(1)
                continue
            }
            dbg("\(path): reader opened fd=\(fd)")
            // tshark/Wireshark open the pipe twice: a short probe, then the real capture. macOS
            // can't tell a writer when a FIFO reader leaves, so if the header went to the probe the
            // real capture would join mid-stream. Wait for the probe to come and go first.
            usleep(300_000)
            if writeAll(fd, pcapGlobalHeader(linktype)) {
                lock.lock(); _attached = true; lock.unlock()
                while true {
                    signal.wait()
                    lock.lock()
                    let rec = queue.isEmpty ? nil : queue.removeFirst()
                    lock.unlock()
                    guard let rec else { continue }
                    if !writeAll(fd, rec) { break }   // reader went away
                    lock.lock(); _written += 1; lock.unlock()
                }
            }
            dbg("\(path): reader gone, errno=\(errno) written=\(_written)")
            close(fd)
            lock.lock(); _attached = false; queue.removeAll(); lock.unlock()
            while signal.wait(timeout: .now()) == .success {}   // drop stale wakeups
        }
    }
}

// MARK: - Recording to regular pcap files

final class Recorder {
    private var handles: [UInt8: FileHandle] = [:]
    let directory: URL
    let wifiURL: URL, bleURL: URL

    init?(directory: URL) {
        self.directory = directory
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let f = DateFormatter()
        f.dateFormat = "yyyyMMdd-HHmmss"
        let stamp = f.string(from: Date())
        wifiURL = directory.appendingPathComponent("wifi-\(stamp).pcap")
        bleURL = directory.appendingPathComponent("ble-\(stamp).pcap")
        for (type, url, lt) in [(REC_WIFI, wifiURL, LINKTYPE_RADIOTAP), (REC_BLE, bleURL, LINKTYPE_BTLE_PHDR)] {
            guard FileManager.default.createFile(atPath: url.path, contents: Data(pcapGlobalHeader(lt))),
                  let h = try? FileHandle(forWritingTo: url) else { return nil }
            h.seekToEndOfFile()
            handles[type] = h
        }
    }

    func write(type: UInt8, record: [UInt8]) {
        handles[type]?.write(Data(record))
    }

    func close() {
        handles.values.forEach { try? $0.close() }
        handles.removeAll()
    }
}

// MARK: - Device discovery

func findSnifferPort() -> String? {
    guard let matching = IOServiceMatching("IOSerialBSDClient") else { return nil }
    var iter: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) == KERN_SUCCESS else { return nil }
    defer { IOObjectRelease(iter) }
    let opts = IOOptionBits(kIORegistryIterateRecursively | kIORegistryIterateParents)
    var svc = IOIteratorNext(iter)
    while svc != 0 {
        defer { IOObjectRelease(svc); svc = IOIteratorNext(iter) }
        let vid = IORegistryEntrySearchCFProperty(svc, "IOService", "idVendor" as CFString, kCFAllocatorDefault, opts) as? Int
        let pid = IORegistryEntrySearchCFProperty(svc, "IOService", "idProduct" as CFString, kCFAllocatorDefault, opts) as? Int
        if vid == kSnifferVID, pid == kSnifferPID,
           let path = IORegistryEntryCreateCFProperty(svc, "IOCalloutDevice" as CFString, kCFAllocatorDefault, 0)?
               .takeRetainedValue() as? String {
            return path
        }
    }
    return nil
}

// MARK: - Bridge

struct BridgeStats {
    var connected = false
    var port = ""
    var deviceChannel = 0
    var deviceHopping = true
    var deviceWifi = 0
    var deviceBle = 0
    var deviceDrops = 0
    var wifiPackets = 0
    var blePackets = 0
}

final class Bridge {
    struct Settings: Equatable {
        var channel = 0          // 0 = hop
        var wifi = true
        var ble = true
    }

    let wifiPipe = PipeOutput(path: kWifiPipe, linktype: LINKTYPE_RADIOTAP)
    let blePipe = PipeOutput(path: kBlePipe, linktype: LINKTYPE_BTLE_PHDR)

    private let lock = NSLock()
    private var stats = BridgeStats()
    private var settings = Settings()
    private var fd: Int32 = -1
    private var recorder: Recorder?

    func start() {
        Darwin.signal(SIGPIPE, SIG_IGN)   // a reader closing a pipe must not kill the app
        mkdir(kPipeDir, 0o755)
        wifiPipe.start()
        blePipe.start()
        let t = Thread { [weak self] in self?.runLoop() }
        t.name = "AtomS3 bridge"
        t.start()
    }

    func snapshot() -> BridgeStats {
        lock.lock(); defer { lock.unlock() }
        return stats
    }

    func apply(_ s: Settings) {
        lock.lock()
        settings = s
        let fd = self.fd
        lock.unlock()
        if fd >= 0 { sendSettings(fd: fd, s) }
    }

    func startRecording(to dir: URL) -> Recorder? {
        let r = Recorder(directory: dir)
        lock.lock(); recorder?.close(); recorder = r; lock.unlock()
        return r
    }

    func stopRecording() {
        lock.lock(); recorder?.close(); recorder = nil; lock.unlock()
    }

    private func sendSettings(fd: Int32, _ s: Settings) {
        let lines = [s.channel == 0 ? "hop" : "chan \(s.channel)",
                     s.wifi ? "wifi on" : "wifi off",
                     s.ble ? "ble on" : "ble off"].joined(separator: "\n") + "\n"
        _ = writeAll(fd, Array(lines.utf8))
    }

    private func openSerial(_ path: String) -> Int32 {
        let fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK)   // opening asserts DTR: the board starts streaming
        guard fd >= 0 else { return -1 }
        var t = termios()
        tcgetattr(fd, &t)
        cfmakeraw(&t)
        t.c_cflag |= tcflag_t(CLOCAL | CREAD)
        tcsetattr(fd, TCSANOW, &t)
        return fd
    }

    private func runLoop() {
        while true {
            guard let port = findSnifferPort() else {
                sleep(1)
                continue
            }
            let fd = openSerial(port)
            if fd < 0 {
                sleep(1)
                continue
            }
            lock.lock()
            self.fd = fd
            stats.connected = true
            stats.port = port
            let s = settings
            lock.unlock()
            sendSettings(fd: fd, s)
            readLoop(fd)
            close(fd)
            lock.lock()
            self.fd = -1
            stats.connected = false
            stats.port = ""
            lock.unlock()
            sleep(1)
        }
    }

    private func readLoop(_ fd: Int32) {
        var buf = [UInt8]()
        buf.reserveCapacity(1 << 17)
        var chunk = [UInt8](repeating: 0, count: 65536)
        var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
        while true {
            let r = poll(&pfd, 1, 1000)
            if r < 0 && errno != EINTR { return }
            if r <= 0 { continue }
            if pfd.revents & Int16(POLLHUP | POLLERR | POLLNVAL) != 0 { return }
            let n = chunk.withUnsafeMutableBytes { read(fd, $0.baseAddress!, $0.count) }
            if n == 0 { return }
            if n < 0 {
                if errno == EAGAIN || errno == EINTR { continue }
                return   // unplugged or switched mode
            }
            buf.append(contentsOf: chunk[0..<n])
            parse(&buf)
        }
    }

    private func parse(_ buf: inout [UInt8]) {
        var i = 0
        let count = buf.count
        while true {
            // find magic
            while i + 1 < count && !(buf[i] == 0xA5 && buf[i + 1] == 0x5A) { i += 1 }
            if i + 8 > count { break }
            let type = buf[i + 2]
            let len = Int(buf[i + 4]) | Int(buf[i + 5]) << 8
            let orig = Int(buf[i + 6]) | Int(buf[i + 7]) << 8
            if len > 4096 { i += 2; continue }   // corrupt header, resync
            if i + 8 + len > count { break }
            let payload = buf[(i + 8)..<(i + 8 + len)]
            handle(type: type, payload: payload, orig: orig)
            i += 8 + len
        }
        if i > 0 { buf.removeFirst(min(i, buf.count)) }
    }

    private func handle(type: UInt8, payload: ArraySlice<UInt8>, orig: Int) {
        switch type {
        case REC_WIFI, REC_BLE:
            let rec = pcapRecord(payload, origLen: orig)
            (type == REC_WIFI ? wifiPipe : blePipe).put(rec)
            lock.lock()
            if type == REC_WIFI { stats.wifiPackets += 1 } else { stats.blePackets += 1 }
            let r = recorder
            lock.unlock()
            r?.write(type: type, record: rec)
        case REC_STATUS:
            guard let obj = try? JSONSerialization.jsonObject(with: Data(payload)) as? [String: Any] else { return }
            lock.lock()
            stats.deviceChannel = obj["ch"] as? Int ?? stats.deviceChannel
            stats.deviceHopping = obj["hop"] as? Bool ?? stats.deviceHopping
            stats.deviceWifi = obj["wifi"] as? Int ?? stats.deviceWifi
            stats.deviceBle = obj["ble"] as? Int ?? stats.deviceBle
            stats.deviceDrops = obj["drop"] as? Int ?? stats.deviceDrops
            lock.unlock()
        default:
            break
        }
    }
}
