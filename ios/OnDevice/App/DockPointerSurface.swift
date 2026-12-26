// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import UIKit

/// The phone becomes one uninterrupted input surface. UIKit can synthesize
/// direct touches for a USB mouse through AssistiveTouch on iPhone.
struct DockPointerSurface: UIViewRepresentable {
    let dock: LocalDock
    var onControls: () -> Void

    func makeUIView(context: Context) -> Pad {
        let pad = Pad(frame:.zero)
        pad.dock = dock
        pad.onControls = onControls
        return pad
    }

    func updateUIView(_ pad: Pad, context: Context) {
        pad.onControls = onControls
    }

    static func dismantleUIView(_ pad: Pad, coordinator: ()) {
        pad.finish()
    }

    final class Pad: UIView {
        weak var dock: LocalDock?
        var onControls: (() -> Void)?
        private var primary: UITouch?
        private var down: UInt8 = 0
        private var lastScroll: CGFloat = 0
        private var pendingScroll: CGFloat = 0

        override init(frame:CGRect) {
            super.init(frame:frame)
            isMultipleTouchEnabled = true
            backgroundColor = UIColor(white:0.055, alpha:1)
            let hover = UIHoverGestureRecognizer(target:self,action:#selector(hovered(_:)))
            addGestureRecognizer(hover)
            let scroll = UIPanGestureRecognizer(target:self,action:#selector(scrolled(_:)))
            scroll.allowedScrollTypesMask = .all
            scroll.allowedTouchTypes = []
            scroll.cancelsTouchesInView = false
            addGestureRecognizer(scroll)
            let controls = UITapGestureRecognizer(target:self,action:#selector(toggleControls))
            controls.numberOfTouchesRequired = 3
            controls.allowedTouchTypes = [NSNumber(value:UITouch.TouchType.direct.rawValue)]
            addGestureRecognizer(controls)
            NotificationCenter.default.addObserver(self, selector:#selector(finish),
                name:UIApplication.willResignActiveNotification,object:nil)
        }

        required init?(coder:NSCoder) { nil }

        @objc private func toggleControls() {
            finish()
            onControls?()
        }

        private func move(_ point:CGPoint, _ buttons:UInt8) {
            guard bounds.width > 1, bounds.height > 1, point.x.isFinite, point.y.isFinite else { return }
            dock?.surfacePoint(Double((point.x-bounds.minX)/bounds.width),
                               Double((point.y-bounds.minY)/bounds.height),buttons)
        }

        @objc private func hovered(_ gesture:UIHoverGestureRecognizer) {
            guard primary == nil && (gesture.state == .began || gesture.state == .changed) else { return }
            move(gesture.location(in:self),0)
        }

        @objc private func scrolled(_ gesture:UIPanGestureRecognizer) {
            if gesture.state == .began { lastScroll=0 }
            let now=gesture.translation(in:self).y
            pendingScroll += (now-lastScroll)/12
            lastScroll=now
            let steps=Int8(max(-12,min(12,pendingScroll.rounded(.towardZero))))
            if steps != 0 {
                pendingScroll -= CGFloat(steps)
                dock?.surfaceScroll(steps)
            }
        }

        override func touchesBegan(_ touches:Set<UITouch>, with event:UIEvent?) {
            if (event?.allTouches?.count ?? 1) >= 3 { finish(); return }
            guard primary == nil, let touch=touches.first else { return }
            primary=touch
            let button:UInt8 = event?.buttonMask.contains(.secondary) == true ? 2 : 1
            let p=touch.location(in:self)
            move(p,0)
            down=button
            move(p,down)
        }

        override func touchesMoved(_ touches:Set<UITouch>, with event:UIEvent?) {
            guard let p=primary, touches.contains(p) else { return }
            move(p.location(in:self),down)
        }

        override func touchesEnded(_ touches:Set<UITouch>, with event:UIEvent?) {
            guard let p=primary, touches.contains(p) else { return }
            move(p.location(in:self),0)
            down=0
            primary=nil
        }

        override func touchesCancelled(_ touches:Set<UITouch>, with event:UIEvent?) { finish() }

        @objc func finish() {
            if down != 0 { dock?.endSurfacePress() }
            down=0
            primary=nil
        }
    }
}
