<#
.SYNOPSIS
  Bridge the AtomS3 sniffer mode (cyan LED) to Wireshark on Windows.

.DESCRIPTION
  The AtomS3 in sniffer mode is a USB serial port (COMx) streaming captured Wi-Fi frames
  and BLE advertisements. This script turns that stream into two live pcap streams on
  Windows named pipes, which Wireshark reads like a capture interface:

    \\.\pipe\atoms3-wifi   802.11 + radiotap   (LINKTYPE_IEEE802_11_RADIOTAP, 127)
    \\.\pipe\atoms3-ble    BLE link layer      (LINKTYPE_BLUETOOTH_LE_LL_WITH_PHDR, 256)

  Nothing to install besides Wireshark: Windows PowerShell compiles the small C# core below.
  Kismet doesn't run natively on Windows; use the Python helper on Linux/macOS for Kismet.

  Run it from the folder you downloaded it to:

    powershell -ExecutionPolicy Bypass -File .\atoms3-sniff.ps1
    powershell -ExecutionPolicy Bypass -File .\atoms3-sniff.ps1 -Channel 6 -NoBle

  It starts Wireshark on the pipes if Wireshark is installed in the usual place
  (-NoWireshark to skip; then in Wireshark: Capture > Options > Manage Interfaces > Pipes,
  or run: wireshark -k -i \\.\pipe\atoms3-wifi).

.PARAMETER Port      COM port (default: find the AtomS3 sniffer automatically)
.PARAMETER Channel   Lock Wi-Fi to one channel 1-13 (default: hop 1-13)
.PARAMETER NoWifi    BLE only
.PARAMETER NoBle     Wi-Fi only
.PARAMETER NoWireshark  Don't start Wireshark
#>
param(
    [string]$Port,
    [ValidateRange(1, 13)][int]$Channel = 0,
    [switch]$NoWifi,
    [switch]$NoBle,
    [switch]$NoWireshark
)
$ErrorActionPreference = "Stop"

if ($PSVersionTable.PSEdition -eq "Core") {
    Write-Warning "Run this with Windows PowerShell (powershell.exe), which every Windows 10/11 has: pwsh lacks the serial port classes."
}

$code = @'
using System;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.IO.Ports;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;

public class AtomS3Pipe
{
    public readonly string Name;
    public long Packets;
    readonly uint linkType;
    NamedPipeServerStream pipe;
    IAsyncResult pending;
    bool connected;

    public AtomS3Pipe(string name, uint linkType)
    {
        Name = name;
        this.linkType = linkType;
        Listen();
    }

    public string Path { get { return @"\\.\pipe\" + Name; } }
    public bool Connected { get { Poll(); return connected; } }

    void Listen()
    {
        pipe = new NamedPipeServerStream(Name, PipeDirection.Out, 1, PipeTransmissionMode.Byte,
                                         PipeOptions.Asynchronous, 0, 1 << 20);
        connected = false;
        pending = pipe.BeginWaitForConnection(null, null);
    }

    void Reset()
    {
        try { pipe.Dispose(); } catch (Exception) { }
        Listen();
    }

    void Poll()
    {
        if (connected || pending == null || !pending.IsCompleted) return;
        try
        {
            pipe.EndWaitForConnection(pending);
            pending = null;
            connected = true;
            byte[] h = new byte[24];
            Put32(h, 0, 0xA1B2C3D4); Put16(h, 4, 2); Put16(h, 6, 4);
            Put32(h, 16, 65535); Put32(h, 20, linkType);
            Write(h, h.Length);
        }
        catch (Exception) { Reset(); }
    }

    void Write(byte[] b, int len)
    {
        try { pipe.Write(b, 0, len); }
        catch (Exception) { Reset(); }   // reader went away: wait for the next one
    }

    static readonly DateTime Epoch = new DateTime(1970, 1, 1, 0, 0, 0, DateTimeKind.Utc);

    public void Put(byte[] src, int off, int len, int origLen)
    {
        Poll();
        if (!connected) return;
        long us = (DateTime.UtcNow - Epoch).Ticks / 10;
        byte[] rec = new byte[16 + len];
        Put32(rec, 0, (uint)(us / 1000000)); Put32(rec, 4, (uint)(us % 1000000));
        Put32(rec, 8, (uint)len); Put32(rec, 12, (uint)Math.Max(origLen, len));
        Buffer.BlockCopy(src, off, rec, 16, len);
        Write(rec, rec.Length);
        Packets++;
    }

    static void Put16(byte[] b, int o, uint v) { b[o] = (byte)v; b[o + 1] = (byte)(v >> 8); }
    static void Put32(byte[] b, int o, uint v) { Put16(b, o, v); Put16(b, o + 2, v >> 16); }
}

public static class AtomS3Bridge
{
    const int RecWifi = 1, RecBle = 2, RecStatus = 3, HdrLen = 8;
    static volatile bool stop;

    public static void Run(string port, int channel, bool noWifi, bool noBle, string wireshark)
    {
        AtomS3Pipe wifi = noWifi ? null : new AtomS3Pipe("atoms3-wifi", 127);
        AtomS3Pipe ble = noBle ? null : new AtomS3Pipe("atoms3-ble", 256);

        SerialPort sp = new SerialPort(port, 115200);
        sp.DtrEnable = true;          // DTR tells the AtomS3 a reader is attached
        sp.RtsEnable = true;
        sp.ReadTimeout = 500;
        sp.ReadBufferSize = 1 << 20;
        sp.Open();
        string cmds = (channel > 0 ? "chan " + channel : "hop") + "\n" +
                      (noWifi ? "wifi off" : "wifi on") + "\n" + (noBle ? "ble off" : "ble on") + "\n";
        byte[] cb = Encoding.ASCII.GetBytes(cmds);
        sp.BaseStream.Write(cb, 0, cb.Length);

        Console.WriteLine("AtomS3 sniffer on " + port);
        if (wifi != null) Console.WriteLine("  Wi-Fi pipe: " + wifi.Path);
        if (ble != null) Console.WriteLine("  BLE pipe:   " + ble.Path);
        Console.WriteLine("Packets flow once Wireshark opens a pipe. Ctrl+C to stop.");
        Console.WriteLine();

        if (!string.IsNullOrEmpty(wireshark))
        {
            string args = "-k" + (wifi != null ? " -i " + wifi.Path : "") + (ble != null ? " -i " + ble.Path : "");
            try { Process.Start(wireshark, args); }
            catch (Exception e) { Console.WriteLine("Couldn't start Wireshark: " + e.Message); }
        }

        Console.CancelKeyPress += delegate(object s, ConsoleCancelEventArgs e) { e.Cancel = true; stop = true; };

        byte[] buf = new byte[1 << 18];
        int have = 0;
        string status = "";
        DateTime lastPrint = DateTime.MinValue;
        try
        {
            while (!stop)
            {
                int n = 0;
                try { n = sp.BaseStream.Read(buf, have, buf.Length - have); }
                catch (TimeoutException) { }
                catch (IOException e) { Console.WriteLine(); Console.WriteLine("Serial port error: " + e.Message + " (unplugged or switched mode?)"); return; }
                have += n;

                int pos = 0;
                while (true)
                {
                    int i = pos;
                    while (i + 1 < have && !(buf[i] == 0xA5 && buf[i + 1] == 0x5A)) i++;
                    pos = i;
                    if (have - pos < HdrLen) break;
                    int type = buf[pos + 2];
                    int len = buf[pos + 4] | (buf[pos + 5] << 8);
                    int orig = buf[pos + 6] | (buf[pos + 7] << 8);
                    if (len > 4096) { pos += 2; continue; }        // corrupt header: resync
                    if (have - pos < HdrLen + len) break;
                    int p = pos + HdrLen;
                    if (type == RecWifi && wifi != null) wifi.Put(buf, p, len, orig);
                    else if (type == RecBle && ble != null) ble.Put(buf, p, len, orig);
                    else if (type == RecStatus) status = Encoding.UTF8.GetString(buf, p, len);
                    pos += HdrLen + len;
                }
                if (pos > 0)
                {
                    Buffer.BlockCopy(buf, pos, buf, 0, have - pos);
                    have -= pos;
                }
                if (have == buf.Length) have = 0;              // garbage: drop it

                if ((DateTime.Now - lastPrint).TotalSeconds >= 1 && status.Length > 0)
                {
                    lastPrint = DateTime.Now;
                    Console.Write("\r" + Describe(status, wifi, ble) + "    ");
                }
            }
        }
        finally
        {
            sp.Close();
            Console.WriteLine();
            Console.WriteLine("Stopped.");
        }
    }

    static string Field(string json, string key)
    {
        Match m = Regex.Match(json, "\"" + key + "\":([a-z0-9]+)");
        return m.Success ? m.Groups[1].Value : "?";
    }

    static string Describe(string st, AtomS3Pipe wifi, AtomS3Pipe ble)
    {
        StringBuilder sb = new StringBuilder();
        sb.Append("ch " + Field(st, "ch") + (Field(st, "hop") == "true" ? " (hopping)" : " (locked)"));
        sb.Append("  wifi " + Field(st, "wifi") + "  ble " + Field(st, "ble"));
        string drop = Field(st, "drop");
        if (drop != "0" && drop != "?") sb.Append("  dropped " + drop);
        if (wifi != null) sb.Append("  wifi->pcap " + wifi.Packets + (wifi.Connected ? "" : " (no reader)"));
        if (ble != null) sb.Append("  ble->pcap " + ble.Packets + (ble.Connected ? "" : " (no reader)"));
        return sb.ToString();
    }
}
'@

if (-not ("AtomS3Bridge" -as [type])) {
    Add-Type -TypeDefinition $code -Language CSharp
}

if (-not $Port) {
    # The serial function of the AtomS3 sniffer: USB\VID_303A&PID_4D13&MI_00\...  "USB Serial Device (COM5)"
    $dev = Get-CimInstance Win32_PnPEntity |
        Where-Object { $_.PNPDeviceID -like 'USB\VID_303A&PID_4D13*' -and $_.Name -match '\((COM\d+)\)' } |
        Select-Object -First 1
    if (-not $dev) {
        Write-Host "AtomS3 sniffer not found. Click the AtomS3 button until the LED is cyan" -ForegroundColor Yellow
        Write-Host "(Hunter orange -> BLE blue -> Wi-Fi blinking -> sniffer cyan), or pass -Port COMx." -ForegroundColor Yellow
        exit 1
    }
    $null = $dev.Name -match '\((COM\d+)\)'
    $Port = $Matches[1]
}

$ws = ""
if (-not $NoWireshark) {
    foreach ($p in @("$env:ProgramFiles\Wireshark\Wireshark.exe", "${env:ProgramFiles(x86)}\Wireshark\Wireshark.exe")) {
        if ($p -and (Test-Path $p)) { $ws = $p; break }
    }
    if (-not $ws) { Write-Host "Wireshark not found in Program Files; start it yourself on the pipes below." }
}

[AtomS3Bridge]::Run($Port, $Channel, [bool]$NoWifi, [bool]$NoBle, $ws)
