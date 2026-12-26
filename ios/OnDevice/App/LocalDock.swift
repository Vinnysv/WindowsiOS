// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Combine
import GameController
import Network
import UIKit

/// Session-scoped input. Only HID usages go to the guest, and no keys,
/// device identifiers or network names are written to diagnostics.
@MainActor
final class LocalDock: ObservableObject {
    @Published private(set) var hasMouse = false
    @Published private(set) var hasKeyboard = false
    @Published private(set) var ethernet = false
    private var path: NWPathMonitor?
    private var mice: [GCMouseInput] = []
    private var devices: [GCMouse] = []
    private var rawEvents: UInt64 = 0
    private var hoverEvents: UInt64 = 0
    private var previousHover: CGPoint?
    private var lastMotionTime: TimeInterval = 0
    private var forwarding = false
    private var surfaceActive = false
    private var surfaceDown: UInt8 = 0
    private var lastSurfaceMove: TimeInterval = 0
    private var lastRawWheel: TimeInterval = 0
    private var surfaceClicks: UInt64 = 0
    private var keyboard: GCKeyboardInput?
    private var pressed = Set<UInt8>()
    private var buttons: UInt8 = 0
    private var wheel: Float = 0
    private var residualX: Float = 0
    private var residualY: Float = 0
    private var generation = 0
    private var tabletMouse = false
    private var motions: UInt64 = 0

    var diagnostic: String {
        let detected = "Mouse interfaces  " + String(mice.count) +
            "\niOS keyboard  " + (hasKeyboard ? "Detected" : "Unavailable") +
            "\nRaw moves / hover  " + String(rawEvents) + " / " + String(hoverEvents) +
            "\nForwarded moves  " + String(motions) +
            "\nSurface clicks  " + String(surfaceClicks) +
            "\nMouse route  " + (surfaceActive ? "Pointer surface" : tabletMouse ? "Tablet" : "Relative") +
            "\nEthernet route  " + (ethernet ? "Active" : "Not detected")
        return detected + "\n\n" + WinIOSBridge.shared.dockReport
    }

    var summary: String {
        var items: [String] = []
        if hasKeyboard { items.append("Keyboard") }
        if hasMouse { items.append("Mouse") }
        if ethernet { items.append("Ethernet route") }
        return items.isEmpty ? "Waiting for accessories" : items.joined(separator: " · ")
    }

    private func valid(_ token: Int) -> Bool {
        generation == token && UIApplication.shared.applicationState == .active && WinIOSBridge.shared.isVMRunning
    }

    func update(input: Bool, preferTablet: Bool) {
        if path == nil {
            let monitor = NWPathMonitor()
            monitor.pathUpdateHandler = { [weak self] status in
                let wired = status.status == .satisfied && status.usesInterfaceType(.wiredEthernet)
                Task { @MainActor [weak self] in self?.ethernet = wired }
            }
            monitor.start(queue: DispatchQueue(label: "WindowsiOS.Desk.Network"))
            path = monitor
        }
        forwarding = input
        var connected = input ? GCMouse.mice() : []
        if input, let current = GCMouse.current, !connected.contains(where: { $0 === current }) {
            connected.append(current)
        }
        let nextMice = connected.compactMap { $0.mouseInput }
        let changed = mice.count != nextMice.count ||
            mice.contains { previous in !nextMice.contains { $0 === previous } }
        let lostHandler = mice.contains { $0.mouseMovedHandler == nil }
        let nextKeyboard = input ? GCKeyboard.coalesced?.keyboardInput : nil
        let toTablet = preferTablet || !WinIOSBridge.shared.usbMouseReady
        guard changed || lostHandler || keyboard !== nextKeyboard || (toTablet != tabletMouse && buttons == 0) else { return }
        releaseInput()
        tabletMouse = toTablet
        keyboard = nextKeyboard
        devices = connected
        mice = nextMice
        hasMouse = !mice.isEmpty
        hasKeyboard = keyboard != nil
        let token = generation
        keyboard?.keyChangedHandler = { [weak self] _, _, key, down in
            let value = Int(key.rawValue)
            guard (4...0xe7).contains(value) else { return }
            let code = UInt8(value)
            Task { @MainActor [weak self] in
                guard let self, self.valid(token) else { return }
                if down {
                    guard self.pressed.insert(code).inserted else { return }
                } else if self.pressed.remove(code) == nil { return }
                WinIOSBridge.shared.sendKeyHid(code, down: down)
            }
        }
        for mouse in mice { bindMouse(mouse, token:token) }
    }

    // Composite USB keyboards and receivers often expose a second,
    // motionless mouse interface. Listen to every available input.
    private func bindMouse(_ mouse:GCMouseInput, token:Int) {
        mouse.mouseMovedHandler = { [weak self] _, dx, dy in
            guard dx.isFinite, dy.isFinite else { return }
            Task { @MainActor [weak self] in
                guard let self, self.valid(token) else { return }
                self.rawEvents &+= 1
                self.lastMotionTime = ProcessInfo.processInfo.systemUptime
                if self.surfaceActive && (self.surfaceDown != 0 || self.lastMotionTime-self.lastSurfaceMove < 0.25) { return }
                self.forward(dx: dx, dy: dy)
            }
        }
        func bind(_ button: GCControllerButtonInput?, _ bit: UInt8) {
            button?.pressedChangedHandler = { [weak self] _, _, down in
                Task { @MainActor [weak self] in
                    guard let self, self.valid(token) else { return }
                    if self.surfaceActive && bit == 1 && (UIAccessibility.isAssistiveTouchRunning ||
                        self.surfaceDown != 0 || ProcessInfo.processInfo.systemUptime-self.lastSurfaceMove<0.25) &&
                        (self.buttons & bit) == 0 { return }
                    if down { self.buttons |= bit } else { self.buttons &= ~bit }
                    if self.tabletMouse {
                        if bit <= 4 { PointerController.shared.setHeldButton(bit, down:down) }
                    } else {
                        WinIOSBridge.shared.sendMouse(dx:0,dy:0,buttons:self.buttons,wheel:0)
                    }
                }
            }
        }
        bind(mouse.leftButton, 1)
        bind(mouse.rightButton, 2)
        bind(mouse.middleButton, 4)
        if let other = mouse.auxiliaryButtons {
            if other.count > 0 { bind(other[0],8) }
            if other.count > 1 { bind(other[1],16) }
        }
        mouse.scroll.valueChangedHandler = { [weak self] _, _, dy in
            guard dy.isFinite else { return }
            Task { @MainActor [weak self] in
                guard let self, self.valid(token) else { return }
                self.lastRawWheel = ProcessInfo.processInfo.systemUptime
                self.wheel += max(-8, min(8, dy))
                let steps = Int8(self.wheel.rounded(.towardZero))
                self.wheel -= Float(steps)
                if steps != 0 {
                    if self.tabletMouse { PointerController.shared.scroll(steps:steps) }
                    else { WinIOSBridge.shared.sendMouse(dx:0,dy:0,buttons:self.buttons,wheel:steps) }
                }
            }
        }
    }

    private func forward(dx:Float,dy:Float) {
        motions &+= 1
        if tabletMouse {
            let p=PointerController.shared
            let width=Double(WinIOSBridge.shared.framebufferWidth)
            let height=Double(WinIOSBridge.shared.framebufferHeight)
            if width>0 && height>0 {
                p.moveAbsolute(x:p.cursorX + Double(dx)/width, y:p.cursorY - Double(dy)/height)
            }
            return
        }
        residualX += min(32766,max(-32766,dx))
        residualY -= min(32766,max(-32766,dy))
        let x = Int32(residualX), y = Int32(residualY)
        residualX -= Float(x)
        residualY -= Float(y)
        if x != 0 || y != 0 {
            WinIOSBridge.shared.sendMouse(dx:x,dy:y,buttons:buttons,wheel:0)
        }
    }

    func hover(_ point:CGPoint?) {
        defer { previousHover=point }
        guard forwarding, let point, let last=previousHover, valid(generation) else { return }
        hoverEvents &+= 1
        guard ProcessInfo.processInfo.systemUptime-lastMotionTime>0.35 else { return }
        let dx=Float(point.x-last.x), dy=Float(last.y-point.y)
        if dx.isFinite && dy.isFinite && (dx != 0 || dy != 0) { forward(dx:dx,dy:dy) }
    }

    func setSurface(_ enabled:Bool) {
        if !enabled { endSurfacePress() }
        surfaceActive=enabled
        previousHover=nil
    }

    func surfacePoint(_ x:Double, _ y:Double, _ state:UInt8) {
        guard surfaceActive, valid(generation) else { return }
        if !forwarding { return }
        if state != 0 && surfaceDown == 0 { surfaceClicks &+= 1 }
        if state == 0 && surfaceDown == 0 { hoverEvents &+= 1 }
        lastSurfaceMove=ProcessInfo.processInfo.systemUptime
        motions &+= 1
        surfaceDown=state
        PointerController.shared.moveAbsolute(x:x,y:y,extraButtons:state)
    }

    func endSurfacePress() {
        guard surfaceDown != 0 else { return }
        surfaceDown=0
        let p=PointerController.shared
        p.moveAbsolute(x:p.cursorX,y:p.cursorY)
    }

    func surfaceScroll(_ amount:Int8) {
        guard surfaceActive, forwarding, valid(generation), ProcessInfo.processInfo.systemUptime-lastRawWheel>0.15 else { return }
        PointerController.shared.scroll(steps:amount)
    }

    func releaseInput() {
        endSurfacePress()
        generation &+= 1
        keyboard?.keyChangedHandler = nil
        for mouse in mice {
            mouse.mouseMovedHandler = nil
            mouse.leftButton.pressedChangedHandler = nil
            mouse.rightButton?.pressedChangedHandler = nil
            mouse.middleButton?.pressedChangedHandler = nil
            mouse.auxiliaryButtons?.prefix(2).forEach { $0.pressedChangedHandler = nil }
            mouse.scroll.valueChangedHandler = nil
        }
        devices.removeAll()
        mice.removeAll()
        previousHover = nil
        keyboard = nil
        for code in pressed { WinIOSBridge.shared.sendKeyHid(code, down:false) }
        pressed.removeAll()
        if buttons != 0 {
            if tabletMouse { PointerController.shared.setHeldButton(buttons & 7, down:false) }
            else { WinIOSBridge.shared.sendMouse(dx:0,dy:0,buttons:0,wheel:0) }
        }
        buttons = 0
        residualX = 0
        residualY = 0
        wheel = 0
        hasMouse = false
        hasKeyboard = false
    }

    func stop() {
        forwarding = false
        releaseInput()
        path?.cancel()
        path = nil
        ethernet = false
    }
}
