// AtomS3 Sniffer: a small Mac app that bridges the AtomS3 sniffer mode to Kismet / Wireshark.

import AppKit
import SwiftUI

@main
struct AtomS3SnifferApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var delegate
    @StateObject private var model = Model.shared

    var body: some Scene {
        WindowGroup("AtomS3 Sniffer") {
            ContentView()
                .environmentObject(model)
                .frame(minWidth: 460, minHeight: 470)
        }
        .windowResizability(.contentSize)
        .commands { CommandGroup(replacing: .newItem) {} }
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
    func applicationWillTerminate(_ notification: Notification) { Model.shared.shutdown() }
}

// MARK: - Model

final class Model: ObservableObject {
    static let shared = Model()

    let bridge = Bridge()
    @Published var stats = BridgeStats()
    @Published var wifiReader = false
    @Published var bleReader = false
    @Published var kismetRunning = false
    @Published var recordingInfo = ""
    @Published var message = ""

    @Published var channel = 0 { didSet { pushSettings() } }
    @Published var wifiOn = true { didSet { pushSettings() } }
    @Published var bleOn = true { didSet { pushSettings() } }
    @Published var recording = false { didSet { if recording != oldValue { toggleRecording() } } }

    private var kismet: Process?
    private var timer: Timer?

    let capturesDir = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Documents/AtomS3 Captures")
    let logDir = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Logs/AtomS3 Sniffer")

    private init() {
        // A Kismet left running by an earlier session that didn't quit cleanly stays attached to the
        // old pipes (which bridge.start() replaces) and would never see data again: stop it.
        let cleanup = Process()
        cleanup.executableURL = URL(fileURLWithPath: "/usr/bin/pkill")
        cleanup.arguments = ["-INT", "-f", "kismet .*-c \(kPipeDir)/"]
        try? cleanup.run()
        cleanup.waitUntilExit()
        bridge.start()
        timer = Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { [weak self] _ in self?.refresh() }
    }

    private func refresh() {
        stats = bridge.snapshot()
        wifiReader = bridge.wifiPipe.attached
        bleReader = bridge.blePipe.attached
        if let k = kismet, !k.isRunning {
            kismet = nil
            kismetRunning = false
            message = "Kismet stopped (exit \(k.terminationStatus)). Log: ~/Library/Logs/AtomS3 Sniffer/kismet.log"
        }
    }

    private func pushSettings() {
        bridge.apply(.init(channel: channel, wifi: wifiOn, ble: bleOn))
    }

    private func toggleRecording() {
        if recording {
            if let r = bridge.startRecording(to: capturesDir) {
                recordingInfo = "Recording to \(r.wifiURL.lastPathComponent), \(r.bleURL.lastPathComponent)"
            } else {
                recordingInfo = "Couldn't create files in \(capturesDir.path)"
                DispatchQueue.main.async { self.recording = false }
            }
        } else {
            bridge.stopRecording()
            if !recordingInfo.hasPrefix("Couldn't") { recordingInfo = "" }
        }
    }

    func revealCaptures() {
        try? FileManager.default.createDirectory(at: capturesDir, withIntermediateDirectories: true)
        NSWorkspace.shared.open(capturesDir)
    }

    // MARK: Kismet

    static func findKismet() -> String? {
        ["/opt/homebrew/bin/kismet", "/usr/local/bin/kismet", "/opt/local/bin/kismet"]
            .first { FileManager.default.isExecutableFile(atPath: $0) }
    }

    func toggleKismet() {
        if let k = kismet {
            k.interrupt()
            message = "Stopping Kismet…"
            return
        }
        guard let path = Model.findKismet() else {
            message = "Kismet not found. Install it with: brew install kismet"
            return
        }
        try? FileManager.default.createDirectory(at: logDir, withIntermediateDirectories: true)
        try? FileManager.default.createDirectory(at: capturesDir, withIntermediateDirectories: true)
        let logURL = logDir.appendingPathComponent("kismet.log")
        FileManager.default.createFile(atPath: logURL.path, contents: nil)
        let log = try? FileHandle(forWritingTo: logURL)

        let p = Process()
        p.executableURL = URL(fileURLWithPath: path)
        var args = ["--no-ncurses"]
        if wifiOn { args += ["-c", "\(kWifiPipe):type=pcapfile,name=AtomS3-WiFi"] }
        if bleOn { args += ["-c", "\(kBlePipe):type=pcapfile,name=AtomS3-BLE"] }
        p.arguments = args
        p.currentDirectoryURL = capturesDir   // Kismet writes its .kismet log database here
        var env = ProcessInfo.processInfo.environment
        env["PATH"] = "/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
        p.environment = env
        p.standardOutput = log
        p.standardError = log
        p.standardInput = FileHandle.nullDevice
        do {
            try p.run()
        } catch {
            message = "Couldn't start Kismet: \(error.localizedDescription)"
            return
        }
        kismet = p
        kismetRunning = true
        message = "Kismet starting… the web UI opens in a few seconds."
        DispatchQueue.main.asyncAfter(deadline: .now() + 4) { [weak self] in
            guard let self, self.kismet?.isRunning == true else { return }
            self.openKismetUI()
            self.message = "Kismet running. Its .kismet log is saved in AtomS3 Captures."
        }
    }

    func openKismetUI() {
        NSWorkspace.shared.open(URL(string: "http://localhost:2501")!)
    }

    // MARK: Wireshark

    func openWireshark(_ pipe: String) {
        guard let ws = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "org.wireshark.Wireshark") else {
            message = "Wireshark not found. Install it from wireshark.org or: brew install --cask wireshark"
            return
        }
        let cfg = NSWorkspace.OpenConfiguration()
        cfg.createsNewApplicationInstance = true
        cfg.arguments = ["-k", "-i", pipe]
        NSWorkspace.shared.openApplication(at: ws, configuration: cfg) { _, err in
            if let err {
                DispatchQueue.main.async { self.message = "Couldn't open Wireshark: \(err.localizedDescription)" }
            }
        }
    }

    func shutdown() {
        bridge.stopRecording()
        if let k = kismet, k.isRunning {
            k.interrupt()
            for _ in 0..<30 where k.isRunning { usleep(100_000) }
            if k.isRunning { k.terminate() }
        }
    }
}

// MARK: - UI

struct ContentView: View {
    @EnvironmentObject var m: Model

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            header
            Divider()
            if m.stats.connected { counters } else { notConnected }
            Divider()
            controls
            Divider()
            tools
            if !m.message.isEmpty {
                Text(m.message).font(.callout).foregroundStyle(.secondary).textSelection(.enabled)
            }
            Spacer(minLength: 0)
        }
        .padding(18)
    }

    private var header: some View {
        HStack(spacing: 10) {
            Circle()
                .fill(m.stats.connected ? Color.cyan : Color.gray.opacity(0.5))
                .frame(width: 14, height: 14)
            VStack(alignment: .leading, spacing: 2) {
                Text(m.stats.connected ? "AtomS3 connected" : "Waiting for AtomS3…").font(.headline)
                Text(m.stats.connected ? m.stats.port : "Looking for the sniffer USB device")
                    .font(.caption).foregroundStyle(.secondary)
            }
        }
    }

    private var notConnected: some View {
        Text("Plug in the AtomS3 and click its button until the LED is **cyan** (orange → blue → blinking → cyan). It connects automatically.")
            .font(.callout)
            .fixedSize(horizontal: false, vertical: true)
    }

    private var counters: some View {
        Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
            GridRow {
                Text("Channel").foregroundStyle(.secondary)
                Text("\(m.stats.deviceChannel)" + (m.stats.deviceHopping ? "  (hopping)" : "  (locked)"))
                    .monospacedDigit()
            }
            GridRow {
                Text("Wi-Fi frames").foregroundStyle(.secondary)
                Text("\(m.stats.wifiPackets)").monospacedDigit()
                pipeBadge(m.wifiReader)
            }
            GridRow {
                Text("BLE packets").foregroundStyle(.secondary)
                Text("\(m.stats.blePackets)").monospacedDigit()
                pipeBadge(m.bleReader)
            }
            if m.stats.deviceDrops > 0 {
                GridRow {
                    Text("Dropped on device").foregroundStyle(.secondary)
                    Text("\(m.stats.deviceDrops)").monospacedDigit()
                }
            }
        }
    }

    private func pipeBadge(_ attached: Bool) -> some View {
        Text(attached ? "→ reader attached" : "no reader")
            .font(.caption)
            .foregroundStyle(attached ? Color.green : Color.secondary)
    }

    private var controls: some View {
        VStack(alignment: .leading, spacing: 10) {
            Picker("Wi-Fi channel", selection: $m.channel) {
                Text("Hop 1–13").tag(0)
                ForEach(1...13, id: \.self) { Text("\($0)").tag($0) }
            }
            .frame(maxWidth: 260)
            HStack(spacing: 20) {
                Toggle("Wi-Fi", isOn: $m.wifiOn)
                Toggle("BLE", isOn: $m.bleOn)
                Toggle("Record to files", isOn: $m.recording)
                Button("Show captures") { m.revealCaptures() }.buttonStyle(.link)
            }
            if !m.recordingInfo.isEmpty {
                Text(m.recordingInfo).font(.caption).foregroundStyle(.secondary)
            }
        }
    }

    private var tools: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Button(m.kismetRunning ? "Stop Kismet" : "Start Kismet") { m.toggleKismet() }
                    .keyboardShortcut("k")
                Button("Open Kismet web UI") { m.openKismetUI() }.disabled(!m.kismetRunning)
            }
            HStack {
                Button("Wireshark: Wi-Fi") { m.openWireshark(kWifiPipe) }
                Button("Wireshark: BLE") { m.openWireshark(kBlePipe) }
            }
            Text("Live pipes: \(kWifiPipe) and \(kBlePipe) (any pcap reader can open them).")
                .font(.caption).foregroundStyle(.secondary).textSelection(.enabled)
        }
    }
}
