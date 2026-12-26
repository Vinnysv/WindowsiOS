// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import UIKit

/// Covers the phone while Windows is on a monitor. iOS moves its own pointer
/// across the phone at the same time, so this keeps its clicks off the app's
/// controls. Position is ignored: the mouse moves Windows directly.
struct DockPointerSurface: UIViewRepresentable {
    var onControls: () -> Void

    func makeUIView(context: Context) -> Pad {
        let pad = Pad(frame: .zero)
        pad.onControls = onControls
        return pad
    }

    func updateUIView(_ pad: Pad, context: Context) { pad.onControls = onControls }

    static func dismantleUIView(_ pad: Pad, coordinator: ()) { pad.endClick() }

    final class Pad: UIView, UIPointerInteractionDelegate {
        var onControls: (() -> Void)?
        private weak var primary: UITouch?
        private var button: UInt8 = 0
        private var scrolled: CGFloat = 0

        override init(frame: CGRect) {
            super.init(frame: frame)
            isMultipleTouchEnabled = true
            backgroundColor = .black
            addInteraction(UIPointerInteraction(delegate: self))
            let scroll = UIPanGestureRecognizer(target: self, action: #selector(wheel(_:)))
            scroll.allowedScrollTypesMask = .all
            scroll.allowedTouchTypes = []
            scroll.cancelsTouchesInView = false
            addGestureRecognizer(scroll)
            let controls = UITapGestureRecognizer(target: self, action: #selector(showControls))
            controls.numberOfTouchesRequired = 3
            controls.allowedTouchTypes = [NSNumber(value: UITouch.TouchType.direct.rawValue)]
            addGestureRecognizer(controls)
        }

        required init?(coder: NSCoder) { nil }

        func pointerInteraction(_ interaction: UIPointerInteraction, styleFor region: UIPointerRegion) -> UIPointerStyle? {
            UIPointerStyle.hidden()
        }

        @objc private func showControls() {
            endClick()
            onControls?()
        }

        @objc private func wheel(_ gesture: UIPanGestureRecognizer) {
            if gesture.state == .began { scrolled = 0 }
            scrolled += gesture.translation(in: self).y / 12
            gesture.setTranslation(.zero, in: self)
            let steps = scrolled.rounded(.towardZero)
            guard steps != 0, steps.isFinite else { return }
            scrolled -= steps
            WinDockInput.shared.touch(wheel: Int(max(-12, min(12, steps))))
        }

        override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
            if (event?.allTouches?.count ?? 1) >= 3 { endClick(); return }
            guard primary == nil, let touch = touches.first else { return }
            primary = touch
            button = event?.buttonMask.contains(.secondary) == true ? 2 : 1
            WinDockInput.shared.touch(button: button, down: true)
        }

        override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
            if let primary, touches.contains(primary) { endClick() }
        }

        override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) { endClick() }

        func endClick() {
            if button != 0 { WinDockInput.shared.touch(button: button, down: false) }
            button = 0
            primary = nil
        }
    }
}
