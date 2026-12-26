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
    private var generation = 0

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

    func update(input: Bool) {
        if path == nil {
            let monitor = NWPathMonitor()
            monitor.pathUpdateHandler = { [weak self] status in
                let wired = status.status == .satisfied && status.usesInterfaceType(.wiredEthernet)
                Task { @MainActor [weak self] in self?.ethernet = wired }
            }
            monitor.start(queue: DispatchQueue(label: "WindowsiOS.Desk.Network"))
            path = monitor
        }
        let nextMouse = input ? GCMouse.mice().first?.mouseInput : nil
        let nextKeyboard = input ? GCKeyboard.coalesced?.keyboardInput : nil
        guard mouse !== nextMouse || keyboard !== nextKeyboard else { return }
        releaseInput()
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
                let p = PointerController.shared
                let w = max(1, Double(WinIOSBridge.shared.framebufferWidth))
                let h = max(1, Double(WinIOSBridge.shared.framebufferHeight))
                guard w > 1, h > 1 else { return }
                p.moveAbsolute(x:p.cursorX + Double(dx)/w, y:p.cursorY - Double(dy)/h)
            }
        }
        func bind(_ button: GCControllerButtonInput?, _ bit: UInt8) {
            button?.pressedChangedHandler = { [weak self] _, _, down in
                Task { @MainActor [weak self] in
                    guard let self, self.valid(token) else { return }
                    if down { self.buttons |= bit } else { self.buttons &= ~bit }
                    PointerController.shared.setHeldButton(bit, down:down)
                }
            }
        }
        bind(mouse?.leftButton, 1)
        bind(mouse?.rightButton, 2)
        bind(mouse?.middleButton, 4)
        mouse?.scroll.valueChangedHandler = { [weak self] _, _, dy in
            guard dy.isFinite else { return }
            Task { @MainActor [weak self] in
                guard let self, self.valid(token) else { return }
                self.wheel += max(-8, min(8, dy))
                let steps = Int8(self.wheel.rounded(.towardZero))
                self.wheel -= Float(steps)
                PointerController.shared.scroll(steps:steps)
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
        mouse?.scroll.valueChangedHandler = nil
        mouse = nil
        keyboard = nil
        for code in pressed { WinIOSBridge.shared.sendKeyHid(code, down:false) }
        pressed.removeAll()
        if buttons != 0 { PointerController.shared.setHeldButton(buttons, down:false) }
        buttons = 0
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
