// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import UIKit

struct WindowsGuestView: View {
    @ObservedObject var vm: VMViewModel
    @Environment(\.dismiss) private var dismiss
    @AppStorage("windows.session.fillsDisplay") private var fillsDisplay = true
    @AppStorage("windows.session.showsLaptopKeyboard") private var showsKeyboard = true
    @AppStorage("windows.session.showsStats") private var showSessionStats = false
    @AppStorage("windows.experimental3D") private var experimental3D = false
    @AppStorage("windows.fixed60") private var fixed60 = false
    @Environment(\.scenePhase) private var phase
    @StateObject private var dock = LocalDock()
    @AppStorage("windows.dockInput") private var dockInput = true
    @State private var showDockReport = false
    @State private var accessoryKeys = false
    @State private var surfaceTools = false
    @State private var display3D = Display3DStatus()
    @State private var showing3DStatus = false
    @State private var confirmWindowTest = false
    @State private var showingControllerProfiles = false
    @State private var showingPerformance = false
    @State private var benchmarkError: String?
    @State private var guestCommandStatus = ""
    @State private var showingSharedFiles = false
    @State private var showsControls = true
    @State private var zoomResetRequest = 0
    @State private var displayCommandTask: Task<Void, Never>?
    @State private var displayDriverSetupError: String?
    @State private var monitorFitError: String?
    @State private var typesCommand = false // the dock's keys would mix in

    private var wants3D: Bool { vm.localVirtualDisplay && experimental3D }
    private var useDock: Bool {
        dockInput &&
        phase == .active && vm.isVMRunning && !vm.systemKeyboardVisible &&
        !showingControllerProfiles && !showingPerformance && !showingSharedFiles &&
        vm.activeSafariURL == nil && !typesCommand
    }

    // Read only host state so the controls work before a guest driver starts
    // and remain usable after a failed mode change or a Windows reset.
    private struct Display3DStatus: Equatable {
        var renderer = 0
        var frame = false
        var firmware = false
        var guest = CGSize.zero
        var monitor = CGSize.zero

        var fitsMonitor: Bool { monitor == .zero || guest == monitor }

        var title: String {
            guard renderer > 0 else { return "3D Graphics Unavailable" }
            return frame ? "3D Display Detected" : "3D Renderer Ready"
        }

        var message: String {
            guard renderer > 0 else {
                return "The 3D renderer did not start. Shut down Windows and turn off VirtIO Display before the next boot to use the firmware display."
            }
            let api = renderer == 3 ? "Direct3D and Vulkan" : "Direct3D"
            let status = "The iPhone renderer supports \(api)."
            if frame {
                return status + (firmware
                    ? " A Windows 3D display frame is available. Turn off Show Firmware Display to view it."
                    : " A Windows 3D display frame is available. Individual apps may still use software rendering.")
            }
            return status + " Waiting for a Windows display frame. Make a restore point before installing the signed ARM64X driver through Windows Device Manager. This experimental driver adds a system service and changes GPU timeout and preemption settings in Windows. The VM could freeze."
        }
    }

    @MainActor private func refresh3DStatus() {
        let next = Display3DStatus(renderer: WinIOSBridge.shared.wddmStatus,
                                   frame: hv3_has_frame() != 0,
                                   firmware: hv3_firmware_forced() != 0,
                                   guest: CGSize(width: Int(WinIOSBridge.shared.framebufferWidth),
                                                 height: Int(WinIOSBridge.shared.framebufferHeight)),
                                   monitor: CGSize(width: Int(WinIOSBridge.shared.monitorWidth),
                                                   height: Int(WinIOSBridge.shared.monitorHeight)))
        if next != display3D { display3D = next }
    }

    var body: some View {
        GeometryReader { geo in
            let safe = geo.safeAreaInsets
            let width = geo.size.width + safe.leading + safe.trailing
            let height = geo.size.height + safe.top + safe.bottom
            let externalDisplay = vm.hasExternalDisplay && vm.usesExternalDisplay
            let landscape = width > height
            let laptop = vm.postureMode == .laptop ||
                (vm.postureMode == .auto && vm.hingeStatusRaw == 2 && !landscape)
            let keyboardHeight = Self.keyboardHeight(for: geo.size.width)
            let lowerHeight = laptop ? panelHeight(
                height: height, landscape: landscape, keyboardHeight: keyboardHeight, bottomInset: safe.bottom
            ) : 0
            let displayHeight = height - safe.top - (landscape ? 0 : lowerHeight)

            ZStack(alignment: .topLeading) {
                Color.black
                MetalDisplayView(
                    trackpadMode: laptop ? .constant(false) : $vm.trackpadMode,
                    rightClickArmed: $vm.rightClickArmed,
                    keyboardVisible: $vm.systemKeyboardVisible,
                    fillsDisplay: fillsDisplay,
                    zoomResetRequest: zoomResetRequest,
                    framebufferSize: CGSize(width: Int(vm.fbWidth), height: Int(vm.fbHeight)),
                    onThreeFingerTap: { showsControls.toggle() }
                )
                .frame(width: geo.size.width, height: max(1, displayHeight))
                .opacity(externalDisplay ? 0 : 1)
                .allowsHitTesting(!externalDisplay)
                .accessibilityHidden(externalDisplay)
                .overlay(alignment: .topTrailing) {
                    if showSessionStats && vm.isVMRunning && displayCommandTask == nil {
                        SessionStatsBadge()
                            .padding(.horizontal, 12)
                            .padding(.top, 10)
                    }
                }
                .offset(x: safe.leading, y: safe.top)
                .accessibilityLabel("Windows display")

                if externalDisplay && !accessoryKeys && dockInput {
                    DockPointerSurface { surfaceTools.toggle() }
                        .frame(width: width, height: height)
                        .overlay { dockStatus }
                        .overlay(alignment: .bottomTrailing) {
                            if surfaceTools {
                                HStack {
                                    Button("Keyboard") { accessoryKeys = true }
                                    Button("Hide") { surfaceTools = false }
                                    controlsMenu
                                }
                                .padding(16)
                                .background(.regularMaterial, in: Capsule())
                                .padding(.bottom, safe.bottom + 12)
                                .padding(.trailing, safe.trailing + 12)
                            }
                        }
                } else if externalDisplay {
                    VStack(spacing: 0) {
                        Label("External display · " + dock.summary, systemImage: "display")
                            .font(.footnote.weight(.medium))
                            .foregroundStyle(.secondary)
                            .padding(.top, max(safe.top, 10))
                        laptopPanel(height: max(1, height - safe.top - 20), keyboardHeight: keyboardHeight,
                                    safe: safe, overlaysDisplay: false)
                    }
                    .frame(width: width, height: height)
                } else if laptop {
                    laptopPanel(
                        height: lowerHeight, keyboardHeight: keyboardHeight, safe: safe, overlaysDisplay: landscape
                    )
                    .frame(width: width, height: lowerHeight)
                    .offset(y: height - lowerHeight)
                } else {
                    Group {
                        if showsControls {
                            HStack(spacing: 10) {
                                Button {
                                    showsKeyboard = true
                                    vm.postureMode = .laptop
                                } label: {
                                    controlIcon("keyboard", label: "Open Windows keyboard")
                                }
                                controlsMenu
                            }
                        } else {
                            Button { showsControls = true } label: {
                                controlIcon("ellipsis", label: "Show Windows controls")
                            }
                            .opacity(0.52)
                        }
                    }
                    .padding(.trailing, max(safe.trailing, 12) + 4)
                    .padding(.bottom, max(safe.bottom, 12) + 8)
                    .frame(width: width, height: height, alignment: .bottomTrailing)
                }

                HingeSensorView { status, angle in
                    vm.updateHinge(statusRaw: status, angleDegrees: angle, viewportSize: CGSize(width: width, height: height))
                }
                .frame(width: 0, height: 0)
                .allowsHitTesting(false)

                // Stay above the guest canvas even when Windows controls are hidden.
                // Disappearing for a sheet or external display also ends the opt-in.
                if vm.isVMRunning && !externalDisplay && !display3D.firmware && displayCommandTask == nil &&
                    !showingControllerProfiles && !showingPerformance && !showingSharedFiles &&
                    vm.activeSafariURL == nil {
                    MetalPreviewControl()
                        .padding(.leading, safe.leading + 12)
                        .padding(.top, safe.top + (showSessionStats ? 42 : 10))
                }
            }
            .frame(width: width, height: height)
            .offset(x: -safe.leading, y: -safe.top)
        }
        .background { Color.black.ignoresSafeArea() }
        .background(alignment: .topLeading) {
            if #available(iOS 27, *) {
                LocalExternalDisplayRegistration()
                    .frame(width: 1, height: 1)
                    .allowsHitTesting(false)
                    .accessibilityHidden(true)
            }
        }
        .ignoresSafeArea(.keyboard)
        .preferredColorScheme(.dark)
        .statusBarHidden()
        .persistentSystemOverlays(.hidden)
        .task(id: wants3D && vm.isVMRunning) { @MainActor in
            guard wants3D && vm.isVMRunning else { return }
            while !Task.isCancelled {
                refresh3DStatus()
                do { try await Task.sleep(for: .seconds(1)) }
                catch { return }
            }
        }
        .task(id: useDock) { @MainActor in
            let enabled = useDock
            while !Task.isCancelled {
                dock.update(input: enabled)
                do { try await Task.sleep(for: .milliseconds(750)) }
                catch { return }
            }
        }
        .onDisappear {
            dock.stop()
            vm.systemKeyboardVisible = false
            displayCommandTask?.cancel()
        }
        .overlay(alignment: .top) {
            if displayCommandTask != nil {
                ProgressView(guestCommandStatus)
                    .padding(12)
                    .background(.regularMaterial, in: Capsule())
                    .padding(.top)
                    .allowsHitTesting(false)
            }
        }
        .alert(display3D.title, isPresented: $showing3DStatus) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(display3D.message)
        }
        .alert("Mouse, keyboard and monitor", isPresented: $showDockReport) {
            Button("Done", role: .cancel) {}
        } message: {
            Text(dock.diagnostic)
        }
        .alert("Check Windows display and input?", isPresented: $confirmWindowTest) {
            Button("Run Check", action: runWindowTest)
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Two PowerShell commands save the monitor layout in Shared Files and open a green test window. Tap inside to turn it magenta. The app checks the center pixel for those colors for up to a minute and saves only pass indicators. Leave the keyboard alone during setup.")
        }
        .alert("Display Driver Setup", isPresented: Binding(
            get: { displayDriverSetupError != nil },
            set: { if !$0 { displayDriverSetupError = nil } }
        )) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(displayDriverSetupError ?? "")
        }
        .alert("Windows Resolution", isPresented: Binding(
            get: { monitorFitError != nil }, set: { if !$0 { monitorFitError = nil } }
        )) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(monitorFitError ?? "")
        }
        .alert("Benchmark", isPresented: Binding(
            get: { benchmarkError != nil }, set: { if !$0 { benchmarkError = nil } }
        )) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(benchmarkError ?? "")
        }
        .sheet(isPresented: $showingControllerProfiles) { LocalControllerProfilesView(vm: vm) }
        .sheet(isPresented: $showingPerformance) {
            LocalPerformanceView(canChangeProfile: false, runBenchmark: vm.usbKeyboardReady && displayCommandTask == nil ? {
                showingPerformance = false
                runBenchmark()
            } : nil)
        }
        .sheet(isPresented: $showingSharedFiles) {
            LocalSharedFilesView(openGuestFolder: vm.usbKeyboardReady && displayCommandTask == nil ? {
                showingSharedFiles = false
                sendDisplayCommand("msedge.exe " + LocalSharedFiles.guestPage, status: "Opening Shared Files…")
            } : nil)
        }
        .sheet(item: $vm.activeSafariURL) { item in
            SafariSheet(url: item.url).ignoresSafeArea()
        }
    }

    private static func keyboardHeight(for width: CGFloat) -> CGFloat {
        let row = min(max(width / 14.5 * 1.35, 24), 42)
        return (row * 5.68 + 25).rounded()
    }

    private func panelHeight(height: CGFloat, landscape: Bool, keyboardHeight: CGFloat, bottomInset: CGFloat) -> CGFloat {
        if landscape { return min((height * 0.62).rounded(), 270) }
        let half = (height / 2).rounded()
        if vm.hingeStatusRaw == 2 { return half }
        return min(half, keyboardHeight + 176 + bottomInset)
    }

    private func laptopPanel(height: CGFloat, keyboardHeight: CGFloat, safe: EdgeInsets, overlaysDisplay: Bool) -> some View {
        let bottom = max(safe.bottom, 10)
        let available = max(1, height - 52 - bottom)
        let trackpadHeight: CGFloat = overlaysDisplay ? 0 : 82
        let keys = min(keyboardHeight, max(1, available - trackpadHeight))
        return VStack(spacing: 8) {
            shortcutBar(overlaysDisplay: overlaysDisplay)
                .frame(height: 34)

            if showsKeyboard {
                LaptopDeckView(vm: vm, keyboardPanelOnly: true, switchPanel: { showsKeyboard = false })
                    .frame(height: keys)
            }
            if !showsKeyboard || !overlaysDisplay {
                HStack(spacing: 10) {
                    VStack(spacing: 6) {
                        Button(action: WinIOSBridge.shared.sendWindowsKey) {
                            controlIcon("square.grid.2x2", label: "Windows Start")
                        }
                        Button { PointerController.shared.clickAtCurrent(buttonMask: 2) } label: {
                            controlIcon("cursorarrow.click.2", label: "Right click")
                        }
                    }
                    TrackpadGlassRepresentable(
                        isTouching: .constant(false), cornerClickState: .constant(0)
                    )
                    .background(.white.opacity(0.09), in: RoundedRectangle(cornerRadius: 18))
                    .accessibilityLabel("Windows trackpad")
                    VStack(spacing: 6) {
                        Menu {
                            Button("Copy") { shortcut(0x06) }
                            Button("Paste") { shortcut(0x19) }
                        } label: {
                            controlIcon("clipboard", label: "Windows clipboard")
                        }
                        controlsMenu
                    }
                }
                .frame(maxHeight: .infinity)
            } else {
                Spacer(minLength: 0)
            }
        }
        .padding(.top, 10)
        .padding(.leading, max(safe.leading, 10))
        .padding(.trailing, max(safe.trailing, 10))
        .padding(.bottom, bottom)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .buttonStyle(.plain)
        .foregroundStyle(.white)
        .background(Color(white: 0.11).opacity(overlaysDisplay ? 0.92 : 1))
    }

    private func shortcutBar(overlaysDisplay: Bool) -> some View {
        HStack(spacing: 6) {
            ScrollView(.horizontal) {
                HStack(spacing: 6) {
                    shortcutButton("Esc", action: WinIOSBridge.shared.sendEscape)
                    shortcutButton("Tab") { WinIOSBridge.shared.tapKeyHid(0x2b) }
                    shortcutButton("Alt Tab", action: WinIOSBridge.shared.sendAltTab)
                    shortcutButton("Undo", symbol: "arrow.uturn.backward") { shortcut(0x1d) }
                    shortcutButton("Redo", symbol: "arrow.uturn.forward") { shortcut(0x1c) }
                }
            }
            .scrollIndicators(.hidden)
            shortcutButton(showsKeyboard ? "Show Trackpad" : "Show Keyboard",
                           symbol: showsKeyboard ? "rectangle.and.hand.point.up.left" : "keyboard") {
                showsKeyboard.toggle()
            }
            if showsKeyboard && overlaysDisplay { controlsMenu }
            shortcutButton("Full Screen", symbol: "arrow.up.left.and.arrow.down.right") {
                vm.postureMode = .fullScreen
                showsControls = true
            }
        }
    }

    private var controlsMenu: some View {
        Menu {
            Picker("Layout", selection: $vm.postureMode) {
                Text("Automatic").tag(PostureMode.auto)
                Text("Full Screen").tag(PostureMode.fullScreen)
                Text("Laptop").tag(PostureMode.laptop)
            }
            Menu("Mouse and Keyboard", systemImage: "computermouse") {
                Toggle("Dock Mouse and Keyboard", isOn: $dockInput)
                Button("Connection Details") { showDockReport = true }
            }
            if vm.hasExternalDisplay {
                if dockInput {
                    Button(accessoryKeys ? "Hide Keyboard Panel" : "Show Keyboard Panel") {
                        accessoryKeys.toggle()
                        surfaceTools = false
                    }
                }
                Button("Match Monitor Resolution", systemImage: "display", action: matchMonitor)
                    .disabled(!canFitMonitor || display3D.monitor == .zero)
                Toggle("Use External Display", isOn: Binding(
                    get: { vm.usesExternalDisplay },
                    set: { WinIOSBridge.shared.usesExternalDisplay = $0 }
                ))
            }
            Toggle("Fixed 60 Hz", isOn: Binding(get: { fixed60 }, set: { enabled in
                fixed60 = enabled
                WinIOSBridge.shared.refreshFrameLimit()
            }))
            Toggle("Fill Screen", isOn: $fillsDisplay)
            Toggle("Show RAM and Thermal Status", isOn: $showSessionStats)
            Button("Reset Zoom", systemImage: "minus.magnifyingglass") { zoomResetRequest += 1 }
            Toggle("Trackpad on Display", isOn: $vm.trackpadMode)
            Button("iOS Keyboard", systemImage: "keyboard") { vm.systemKeyboardVisible.toggle() }
            Button("Controller Profiles", systemImage: "gamecontroller") { showingControllerProfiles = true }
            Button("Performance", systemImage: "speedometer") { showingPerformance = true }
            Button("Shared Files", systemImage: "arrow.left.arrow.right") { showingSharedFiles = true }
            Button("Ctrl Alt Del", systemImage: "keyboard") { WinIOSBridge.shared.sendCtrlAltDel() }
            if wants3D {
                if display3D.renderer > 0 {
                    Menu("Windows Displays", systemImage: "rectangle.on.rectangle") {
                        if vm.isDisplayTrial {
                            Button("Check Window and Touch") { confirmWindowTest = true }
                        }
                        Button("Move Active Window Left") {
                            WinIOSBridge.shared.sendKeyCombo(withModifiers: [0xe3, 0xe1], key: 0x50)
                        }
                        Button("Move Active Window Right") {
                            WinIOSBridge.shared.sendKeyCombo(withModifiers: [0xe3, 0xe1], key: 0x4f)
                        }
                        Button("Display Settings") { sendDisplayCommand("ms-settings:display") }
                        Button("Set 1024 × 768") { setWindowsSize(width: 1024, height: 768) }
                        Button("PC Screen Only · VirtIO") { sendDisplayCommand("DisplaySwitch.exe /internal") }
                        if vm.isDisplayTrial {
                            Button("Second Screen Only") { sendDisplayCommand("DisplaySwitch.exe /external") }
                            Button("Duplicate Displays") { sendDisplayCommand("DisplaySwitch.exe /clone") }
                        }
                    }
                    .disabled(!vm.usbKeyboardReady || displayCommandTask != nil)
                }
                Button("Open Device Manager", systemImage: "display") {
                    sendDisplayCommand("devmgmt.msc")
                }
                .disabled(!vm.usbKeyboardReady || displayCommandTask != nil || display3D.renderer <= 0)
                Button {
                    refresh3DStatus()
                    showing3DStatus = true
                } label: {
                    Label(display3D.title, systemImage: "info.circle")
                }
                Toggle(isOn: Binding(
                    get: { display3D.firmware },
                    set: { enabled in
                        if enabled { glink_preview_enable(0) }
                        hv3_force_firmware(enabled ? 1 : 0)
                        refresh3DStatus()
                    }
                )) {
                    Label("Show Firmware Display", systemImage: "display")
                }
                .accessibilityIdentifier("session.showFirmwareDisplay")
            } else if vm.localVirtualDisplay {
                Button("Install Display Driver", systemImage: "display", action: installDisplayDriver)
                    .disabled(!vm.usbKeyboardReady || displayCommandTask != nil)
                Button("Use VirtIO Display Only", systemImage: "display") {
                    sendDisplayCommand("DisplaySwitch.exe /internal")
                }
                .disabled(!vm.usbKeyboardReady || displayCommandTask != nil)
            }
            Menu("Windows Shortcuts", systemImage: "square.grid.2x2") {
                Button("Start Menu", action: WinIOSBridge.shared.sendWindowsKey)
                Button("File Explorer") {
                    WinIOSBridge.shared.sendKeyCombo(withModifiers: [0xe3], key: 0x08)
                }
                Button("Edge", action: vm.launchGuestEdgeBrowser)
                Button("Paint", action: vm.launchGuestPaint)
                Button("Antigravity", action: vm.launchGuestAntigravity)
                Toggle("Open Guest Links in Safari", isOn: Binding(
                    get: { vm.useSafariForOAuth },
                    set: { enabled in if enabled != vm.useSafariForOAuth { vm.toggleOAuthBrowserMode() } }
                ))
            }
            Divider()
            Button("Hide Controls", systemImage: "rectangle.dashed") {
                vm.postureMode = .fullScreen
                showsControls = false
            }
            Button("Windows Power Button", systemImage: "power") { WinIOSBridge.shared.pressPowerButton() }
            Button("Back to Windows iOS", systemImage: "chevron.backward") {
                WinIOSBridge.shared.flushDisks()
                dismiss()
            }
        } label: {
            controlIcon("ellipsis", label: "Windows session options")
        }
        .menuStyle(.borderlessButton)
    }

    private func controlIcon(_ symbol: String, label: String) -> some View {
        Image(systemName: symbol)
            .font(.system(size: 16, weight: .semibold))
            .foregroundStyle(.white)
            .frame(width: 40, height: 40)
            .background(.black.opacity(0.64), in: Circle())
            .overlay(Circle().strokeBorder(.white.opacity(0.12)))
            .accessibilityLabel(label)
    }

    private func shortcutButton(_ label: String, symbol: String? = nil, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Group {
                if let symbol { Image(systemName: symbol) }
                else { Text(label) }
            }
            .font(.system(size: 12, weight: .semibold))
            .padding(.horizontal, 9)
            .frame(minWidth: 31, minHeight: 34)
            .background(.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 8))
        }
        .accessibilityLabel(label)
    }

    private var canFitMonitor: Bool {
        display3D.frame && !display3D.firmware && vm.usbKeyboardReady && displayCommandTask == nil
    }

    private var dockStatus: some View {
        VStack(spacing: 14) {
            VStack(spacing: 14) {
                Image(systemName: "display").font(.largeTitle)
                Text("Windows is on the monitor").font(.title3.weight(.semibold))
                Text(dock.summary).font(.footnote)
                Text("Three-finger tap for controls").font(.footnote)
            }
            .foregroundStyle(.secondary)
            .allowsHitTesting(false)
            if canFitMonitor && !display3D.fitsMonitor {
                // Not automatic: it types a command, which must not end up in
                // the sign-in box.
                Button(action: matchMonitor) {
                    Text("Set Windows to \(Int(display3D.monitor.width)) × \(Int(display3D.monitor.height))")
                        .font(.headline)
                        .padding(.horizontal, 10)
                        .frame(minHeight: 36)
                }
                .buttonStyle(.borderedProminent)
                Text("At the Windows desktop. Windows remembers it.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
        }
    }

    private func matchMonitor() {
        let size = display3D.monitor
        guard size != .zero else { return }
        WinIOSBridge.shared.requestMonitorMode() // adds a size Windows doesn't list
        setWindowsSize(width: Int(size.width), height: Int(size.height))
    }

    private func setWindowsSize(width: Int, height: Int) {
        guard displayCommandTask == nil else { return }
        let fit = LocalMonitorFit(width: width, height: height)
        guestCommandStatus = "Setting Windows to \(width) × \(height)…"
        displayCommandTask = Task { @MainActor in
            defer {
                fit.cleanup()
                displayCommandTask = nil
            }
            do {
                try fit.prepare()
                try await performGuestCommand(fit.command, diagnostic: true)
                try await fit.finish()
            } catch is CancellationError {
                return
            } catch {
                monitorFitError = error.localizedDescription
            }
        }
    }

    private func shortcut(_ key: UInt8) {
        WinIOSBridge.shared.sendKeyCombo(withModifiers: [0xe0], key: key)
    }

    private func installDisplayDriver() {
        guard !wants3D else { return }
        let driverFolder = URL.documentsDirectory.appending(path: "Shared/VirtioDisplay", directoryHint: .isDirectory)
        let driverFiles = ["viogpudo.inf", "viogpudo.cat", "viogpudo.sys"]
        guard driverFiles.allSatisfy({
            FileManager.default.isReadableFile(atPath: driverFolder.appending(path: $0).path)
        }) else {
            displayDriverSetupError = "Copy the Windows 11 Arm64 VirtIO driver files into Shared/VirtioDisplay in Files, then try again."
            return
        }

        let script = #"""
        @echo off
        setlocal
        set "driver_dir=%TEMP%\VirtioDisplay"
        mkdir "%driver_dir%" 2>nul
        for %%F in (viogpudo.inf viogpudo.cat viogpudo.sys) do (
            curl.exe -fsS --noproxy 10.0.2.4 --connect-timeout 4 --max-time 12 --retry 2 --retry-all-errors "http://10.0.2.4/VirtioDisplay/%%F" -o "%driver_dir%\%%F"
            if errorlevel 1 exit /b 1
        )
        pnputil /add-driver "%driver_dir%\viogpudo.inf" /install
        if errorlevel 1 exit /b %errorlevel%
        timeout /t 4 /nobreak >nul
        DisplaySwitch.exe /internal
        """#
        do {
            let setupURL = driverFolder.appending(path: "WindowsiOS-Setup.cmd")
            let contents = script.replacingOccurrences(of: "\n", with: "\r\n") + "\r\n"
            try contents.write(to: setupURL, atomically: true, encoding: .utf8)
        } catch {
            displayDriverSetupError = error.localizedDescription
            return
        }

        sendDisplayCommand(
            #"cmd.exe /k curl.exe -fsS --noproxy 10.0.2.4 --connect-timeout 4 --max-time 12 --retry 2 --retry-all-errors http://10.0.2.4/VirtioDisplay/WindowsiOS-Setup.cmd -o "%TEMP%\VirtioDisplaySetup.cmd" && call "%TEMP%\VirtioDisplaySetup.cmd""#,
            asAdministrator: true
        )
    }

    private func runBenchmark() {
        guard displayCommandTask == nil else { return }
        let benchmark = LocalBenchmark()
        let profile = LocalPerformanceProfile.current
        guestCommandStatus = "Running Windows benchmark…"
        displayCommandTask = Task { @MainActor in
            defer {
                benchmark.cleanup()
                displayCommandTask = nil
            }
            do {
                try benchmark.prepare()
                try await performGuestCommand(benchmark.command)
                let result = try await benchmark.measure(startThermal: ProcessInfo.processInfo.thermalState.rawValue)
                try LocalPerformanceView.save(result, profile: profile)
                showingPerformance = true
            } catch is CancellationError {
                return
            } catch {
                benchmarkError = error.localizedDescription
            }
        }
    }

    private func sendDisplayCommand(_ command: String, asAdministrator: Bool = false,
                                    status: String = "Updating Windows display…") {
        guard displayCommandTask == nil else { return }
        guestCommandStatus = status
        displayCommandTask = Task { @MainActor in
            defer { displayCommandTask = nil }
            try? await performGuestCommand(command, asAdministrator: asAdministrator)
        }
    }

    private func runWindowTest() {
        guard displayCommandTask == nil, vm.isDisplayTrial else { return }
        let name = "Screen-" + String(UUID().uuidString.prefix(8)).lowercased() + ".txt"
        let path = URL.documentsDirectory.appending(path: "Shared/" + name)
        let inspect = #"powershell -NoProfile "Add-Type -AssemblyName System.Windows.Forms;$s=[Windows.Forms.Screen]::AllScreens;iwr http://10.0.2.4/\#(name) -UseBasicParsing -Method Put -Body (($s|%{[int]$_.Primary,$_.Bounds})-join ',')""#
        let display = #"powershell -NoProfile "Add-Type -AssemblyName System.Windows.Forms;$f=New-Object Windows.Forms.Form;$f.Text='Tap here';$f.StartPosition=1;$f.TopMost=1;$f.BackColor='Lime';$f.Add_Click({$f.BackColor='Magenta'});$f.ShowDialog()""#
        guestCommandStatus = "Reading Windows screen layout…"
        displayCommandTask = Task { @MainActor in
            defer { displayCommandTask = nil }
            do {
                try await performGuestCommand(inspect, diagnostic: true)
                for _ in 0..<100 {
                    if FileManager.default.fileExists(atPath: path.path) { break }
                    try await Task.sleep(for: .milliseconds(200))
                }
                guard FileManager.default.fileExists(atPath: path.path) else {
                    displayDriverSetupError = "No screen layout received. Make sure Windows is at the desktop before running the check."
                    return
                }
                guestCommandStatus = "Opening the green window…"
                hv3_start_color_test()
                try await performGuestCommand(display, diagnostic: true)
            } catch { return }
        }
    }

    private func performGuestCommand(_ command: String, asAdministrator: Bool = false,
                                     diagnostic: Bool = false) async throws {
        typesCommand = true
        defer { typesCommand = false }
        vm.systemKeyboardVisible = false
        // Let the session menu dismiss before opening the Windows Run dialog.
        try await Task.sleep(for: .milliseconds(400))
        let bridge = WinIOSBridge.shared
        guard bridge.isVMRunning else { throw CancellationError() }
        bridge.sendKeyCombo(withModifiers: [0xe3], key: 0x15) // Win+R
        try await Task.sleep(for: .seconds(2))
        guard bridge.isVMRunning else { throw CancellationError() }
        bridge.sendKeyCombo(withModifiers: [0xe0], key: 0x04) // Ctrl+A
        try await Task.sleep(for: .milliseconds(150))
        var sent = bridge.usbEventsDelivered
        for character in command {
            guard bridge.isVMRunning, let (usage, shift) = MetalCanvasUIView.asciiToHID(character) else {
                throw CancellationError()
            }
            if diagnostic {
                // Send complete, ordered HID transitions. Limit the number
                // of outstanding reports if Windows is busy starting up.
                if shift { bridge.sendKeyHid(0xe1, down: true) }
                bridge.sendKeyHid(usage, down: true)
                bridge.sendKeyHid(usage, down: false)
                if shift { bridge.sendKeyHid(0xe1, down: false) }
                sent += shift ? 4 : 2
                if sent > bridge.usbEventsDelivered + 48 {
                    for _ in 0..<100 {
                        if sent <= bridge.usbEventsDelivered + 12 { break }
                        try await Task.sleep(for: .milliseconds(20))
                    }
                    guard sent <= bridge.usbEventsDelivered + 48 else { throw CancellationError() }
                }
                try await Task.sleep(for: .milliseconds(20))
                continue
            } else if shift {
                bridge.sendKeyCombo(withModifiers: [0xe1], key: usage)
            } else {
                bridge.tapKeyHid(usage)
            }
            try await Task.sleep(for: .milliseconds(90))
        }
        guard bridge.isVMRunning else { throw CancellationError() }
        if asAdministrator {
            bridge.sendKeyCombo(withModifiers: [0xe0, 0xe1], key: 0x28) // Ctrl+Shift+Enter
        } else {
            bridge.tapKeyHid(0x28)
        }
    }
}

private struct MetalPreviewControl: View {
    private enum Mode { case unavailable, ready, active }
    @Environment(\.scenePhase) private var scenePhase
    @State private var mode: Mode = .unavailable

    // Only the native button may opt in. Polling observes the mailbox and
    // its expiry without copying frames or invalidating the whole guest view.
    private func refresh() {
        let next: Mode = glink_preview_enabled() != 0 ? .active :
            (glink_preview_available() != 0 ? .ready : .unavailable)
        if next != mode { mode = next }
    }

    private func stop() {
        glink_preview_enable(0)
        mode = .unavailable
    }

    var body: some View {
        ZStack {
            if mode != .unavailable && scenePhase == .active {
                let active = mode == .active
                Button {
                    glink_preview_enable(active ? 0 : 1)
                    refresh()
                } label: {
                    Label(active ? "Exit Metal preview" : "Metal preview",
                          systemImage: active ? "xmark.circle.fill" : "play.fill")
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(active ? Color.black : Color.white)
                        .padding(.horizontal, 14)
                        .frame(minHeight: 44)
                        .background(active ? Color.mint : Color.black.opacity(0.88), in: Capsule())
                        .contentShape(Capsule())
                }
                .buttonStyle(.plain)
                .accessibilityHint(active ? "Return to the Windows desktop" : "Show the live Metal surface full screen")
                .accessibilityIdentifier("session.metalPreview")
            }
        }
        .task(id: scenePhase) { @MainActor in
            guard scenePhase == .active else { return }
            while !Task.isCancelled {
                refresh()
                do { try await Task.sleep(for: .milliseconds(250)) }
                catch { return }
            }
        }
        .onChange(of: scenePhase) { _, phase in
            if phase != .active { stop() }
        }
        .onDisappear { stop() }
    }
}

private struct SessionStatsBadge: View {
    var body: some View {
        TimelineView(.periodic(from: .now, by: 2)) { _ in
            let bytes = WinIOSBridge.shared.appMemoryFootprintBytes
            let memory = bytes == 0 ? "Unavailable" : ByteCountFormatter.string(fromByteCount: Int64(bytes), countStyle: .memory)
            HStack(spacing: 10) {
                Label("App RAM \(memory)", systemImage: "memorychip")
                Label(thermalDescription, systemImage: "thermometer.medium")
            }
            .font(.caption2.weight(.medium).monospacedDigit())
            .lineLimit(1)
            .minimumScaleFactor(0.75)
            .foregroundStyle(.white)
            .padding(.horizontal, 10)
            .padding(.vertical, 5)
            .background(.black.opacity(0.82), in: Capsule())
            .accessibilityElement(children: .combine)
            .accessibilityIdentifier("session.stats")
        }
        .allowsHitTesting(false)
    }

    private var thermalDescription: String {
        switch ProcessInfo.processInfo.thermalState {
        case .nominal: "Thermal Normal"
        case .fair: "Thermal Fair"
        case .serious: "Thermal Serious"
        case .critical: "Thermal Critical"
        @unknown default: "Thermal Unknown"
        }
    }
}
