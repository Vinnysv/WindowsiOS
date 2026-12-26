// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Combine
import Network
import UIKit

/// What is plugged in, and whether it belongs to Windows right now. The input
/// itself goes through WinDockInput and never touches the main actor. No keys,
/// device identifiers or network names are written to diagnostics.
@MainActor
final class LocalDock: ObservableObject {
    @Published private(set) var hasMouse = false
    @Published private(set) var hasKeyboard = false
    @Published private(set) var ethernet = false
    private var path: NWPathMonitor?

    var diagnostic: String {
        WinDockInput.shared.report +
            "\nEthernet route  " + (ethernet ? "Active" : "Not detected") +
            "\n\n" + WinIOSBridge.shared.dockReport
    }

    var summary: String {
        var items: [String] = []
        if hasKeyboard { items.append("Keyboard") }
        if hasMouse { items.append("Mouse") }
        if ethernet { items.append("Ethernet") }
        return items.isEmpty ? "Waiting for accessories" : items.joined(separator: " · ")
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
        let active = input && UIApplication.shared.applicationState == .active
        let devices = WinDockInput.shared
        devices.use(mouse: active, keyboard: active)
        if hasMouse != (devices.mouseCount > 0) { hasMouse.toggle() }
        if hasKeyboard != devices.hasKeyboard { hasKeyboard.toggle() }
    }

    func stop() {
        WinDockInput.shared.use(mouse: false, keyboard: false)
        hasMouse = false
        hasKeyboard = false
        path?.cancel()
        path = nil
        ethernet = false
    }
}
