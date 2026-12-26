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
    private var mouse: GCMouseInput?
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
        let detected = "iOS mouse  " + (hasMouse ? "Detected" : "Unavailable") +
            "\niOS keyboard  " + (hasKeyboard ? "Detected" : "Unavailable") +
            "\nMotion events  " + String(motions) +
            "\nMouse route  " + (tabletMouse ? "Tablet" : "Relative") +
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
        let nextMouse = input ? (GCMouse.current ?? GCMouse.mice().first)?.mouseInput : nil
        let nextKeyboard = input ? GCKeyboard.coalesced?.keyboardInput : nil
        let toTablet = preferTablet || !WinIOSBridge.shared.usbMouseReady
        guard mouse !== nextMouse || keyboard !== nextKeyboard || (toTablet != tabletMouse && buttons == 0) else { return }
        releaseInput()
        tabletMouse = toTablet
        keyboard = nextKeyboard
        mouse = nextMouse
        hasMouse = mouse != nil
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
        mouse?.mouseMovedHandler = { [weak self] _, dx, dy in
            guard dx.isFinite, dy.isFinite else { return }
            Task { @MainActor [weak self] in
                guard let self, self.valid(token) else { return }
                self.motions &+= 1
                if self.tabletMouse {
                    let p=PointerController.shared
                    let width=Double(WinIOSBridge.shared.framebufferWidth)
                    let height=Double(WinIOSBridge.shared.framebufferHeight)
                    if width>0 && height>0 {
                        p.moveAbsolute(x:p.cursorX + Double(dx)/width, y:p.cursorY - Double(dy)/height)
                    }
                    return
                }
                self.residualX += min(32766,max(-32766,dx))
                self.residualY -= min(32766,max(-32766,dy))
                let x = Int32(self.residualX), y = Int32(self.residualY)
                self.residualX -= Float(x)
                self.residualY -= Float(y)
                if x != 0 || y != 0 {
                    WinIOSBridge.shared.sendMouse(dx:x,dy:y,buttons:self.buttons,wheel:0)
                }
            }
        }
        func bind(_ button: GCControllerButtonInput?, _ bit: UInt8) {
            button?.pressedChangedHandler = { [weak self] _, _, down in
                Task { @MainActor [weak self] in
                    guard let self, self.valid(token) else { return }
                    if down { self.buttons |= bit } else { self.buttons &= ~bit }
                    if self.tabletMouse {
                        if bit <= 4 { PointerController.shared.setHeldButton(bit, down:down) }
                    } else {
                        WinIOSBridge.shared.sendMouse(dx:0,dy:0,buttons:self.buttons,wheel:0)
                    }
                }
            }
        }
        bind(mouse?.leftButton, 1)
        bind(mouse?.rightButton, 2)
        bind(mouse?.middleButton, 4)
        if let other = mouse?.auxiliaryButtons {
            if other.count > 0 { bind(other[0],8) }
            if other.count > 1 { bind(other[1],16) }
        }
        mouse?.scroll.valueChangedHandler = { [weak self] _, _, dy in
            guard dy.isFinite else { return }
            Task { @MainActor [weak self] in
                guard let self, self.valid(token) else { return }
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

    func releaseInput() {
        generation &+= 1
        keyboard?.keyChangedHandler = nil
        mouse?.mouseMovedHandler = nil
        mouse?.leftButton.pressedChangedHandler = nil
        mouse?.rightButton?.pressedChangedHandler = nil
        mouse?.middleButton?.pressedChangedHandler = nil
        mouse?.auxiliaryButtons?.prefix(2).forEach { $0.pressedChangedHandler = nil }
        mouse?.scroll.valueChangedHandler = nil
        mouse = nil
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
        releaseInput()
        path?.cancel()
        path = nil
        ethernet = false
    }
}
