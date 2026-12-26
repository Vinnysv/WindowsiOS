// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

/// Sets the resolution of Windows' VirtIO display from inside Windows.
/// The driver announces a new monitor size, but its helper stops looking for
/// the display at the firmware's adapter, so nothing in Windows acts on it.
/// Windows saves the size and uses it again after a restart.
struct LocalMonitorFit {
    let width: Int
    let height: Int
    let directory = LocalSharedFiles.directory.appendingPathComponent(".windowsios-monitor-\(UUID().uuidString.prefix(8))", isDirectory: true)
    private var result: URL { directory.appendingPathComponent("result.txt") }

    var command: String {
        let address = "http://10.0.2.4/\(directory.lastPathComponent)/run.ps1"
        return #"powershell -NoProfile -Command "iex (curl.exe -fsS --noproxy 10.0.2.4 --max-time 8 \#(address) | Out-String)""#
    }

    var script: String {
        #"""
        $ErrorActionPreference = 'Stop'
        $resultFile = Join-Path $env:TEMP 'WindowsIOS-\#(directory.lastPathComponent).txt'
        $displays = @()
        try {
            $api = Add-Type -PassThru -Namespace WindowsiOS -Name Display -MemberDefinition '
                [DllImport("user32.dll", CharSet = CharSet.Unicode)]
                public static extern bool EnumDisplayDevicesW(string a, uint i, byte[] d, uint f);
                [DllImport("user32.dll", CharSet = CharSet.Unicode)]
                public static extern bool EnumDisplaySettingsExW(string a, uint i, byte[] m, uint f);
                [DllImport("user32.dll", CharSet = CharSet.Unicode)]
                public static extern int ChangeDisplaySettingsExW(string a, byte[] m, IntPtr w, uint f, IntPtr p);'
            function Get-Text($bytes, $at, $size) {
                ([Text.Encoding]::Unicode.GetString($bytes, $at, $size) -split [char]0)[0]
            }
            $name = $null
            for ($i = 0; $i -lt 32; $i++) {
                $d = New-Object byte[] 840
                [BitConverter]::GetBytes([int]840).CopyTo($d, 0)
                if (!$api::EnumDisplayDevicesW([NullString]::Value, $i, $d, 0)) { break }
                $on = [BitConverter]::ToInt32($d, 324) -band 1
                $id = Get-Text $d 328 256
                if ($on) { $displays += $id }
                if ($on -and $id -like 'PCI\VEN_1AF4&DEV_1050*') { $name = Get-Text $d 4 64; break }
            }
            if (!$name) { throw 'inactive' }
            $best = $null
            $top = [long]0
            for ($i = 0; $i -lt 4096; $i++) {
                $m = New-Object byte[] 220
                $m[68] = 220
                if (!$api::EnumDisplaySettingsExW($name, $i, $m, 0)) { break }
                $bits = [BitConverter]::ToInt32($m, 168)
                $w = [long][BitConverter]::ToInt32($m, 172)
                $h = [long][BitConverter]::ToInt32($m, 176)
                $hz = [BitConverter]::ToInt32($m, 184)
                if ($bits -ne 32 -or $w -gt \#(width) -or $h -gt \#(height)) { continue }
                if ([Math]::Abs($w * \#(height) - $h * \#(width)) -gt 8 * \#(height)) { continue }
                $score = $w * $h * 1000 - [Math]::Abs($hz - 60)
                if ($score -gt $top) { $top = $score; $best = $m }
            }
            if (!$best) { throw 'unlisted' }
            # Bit depth, width, height and refresh rate. Position stays as it is.
            [BitConverter]::GetBytes([int]0x5C0000).CopyTo($best, 72)
            $code = $api::ChangeDisplaySettingsExW($name, $best, [IntPtr]::Zero, 1, [IntPtr]::Zero)
            if ($code -ne 0) { throw "refused $code" }
            $text = 'ok {0} {1} {2}' -f [BitConverter]::ToInt32($best, 172), [BitConverter]::ToInt32($best, 176), [BitConverter]::ToInt32($best, 184)
        } catch {
            $text = "failed $_ | " + ($displays -join ', ')
        }
        try {
            [IO.File]::WriteAllText($resultFile, $text)
            curl.exe -fsS --noproxy 10.0.2.4 --max-time 8 -T $resultFile 'http://10.0.2.4/\#(directory.lastPathComponent)/result.txt'
        } finally {
            Remove-Item $resultFile -ErrorAction SilentlyContinue
        }
        """#
    }

    func prepare() throws {
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        try script.write(to: directory.appendingPathComponent("run.ps1"), atomically: true, encoding: .utf8)
    }

    func cleanup() { try? FileManager.default.removeItem(at: directory) }

    @MainActor
    func finish() async throws {
        for _ in 0..<150 {
            try await Task.sleep(for: .milliseconds(400))
            guard WinIOSBridge.shared.isVMRunning else { throw CancellationError() }
            guard let text = try? String(contentsOf: result, encoding: .utf8), !text.isEmpty else { continue }
            // Kept for the cable report. The dock uses the port while this runs.
            try? text.write(to: URL.documentsDirectory.appending(path: "monitor_fit.txt"), atomically: true, encoding: .utf8)
            if text.hasPrefix("ok ") { return }
            if text.hasPrefix("failed inactive") { throw Failure.inactive }
            if text.hasPrefix("failed unlisted") { throw Failure.unlisted }
            throw Failure.refused(String(text.prefix(160)))
        }
        throw Failure.timeout
    }

    enum Failure: LocalizedError {
        case inactive, unlisted, timeout, refused(String)
        var errorDescription: String? {
            switch self {
            case .inactive: "Windows isn't using the VirtIO display. Choose Windows Displays, then PC Screen Only · VirtIO, and try again."
            case .unlisted: "Windows doesn't offer this monitor's size yet. Restart Windows and try again."
            case .timeout: "Windows didn't reply. Sign in to the Windows desktop, then try again."
            case .refused(let reason): "Windows didn't change the resolution (\(reason))."
            }
        }
    }
}
