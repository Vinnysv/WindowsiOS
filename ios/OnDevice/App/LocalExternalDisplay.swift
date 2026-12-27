// SPDX-License-Identifier: GPL-2.0-or-later
import Metal
import SwiftUI
import UIKit

final class LocalExternalDisplayDelegate: UIResponder, UIWindowSceneDelegate {
    var window: UIWindow?

    func scene(_ scene: UIScene, willConnectTo session: UISceneSession,
               options connectionOptions: UIScene.ConnectionOptions) {
        guard let scene = scene as? UIWindowScene else { return }
        scene.screen.overscanCompensation = .none // a monitor shows every pixel
        let window = UIWindow(windowScene: scene)
        window.isOpaque = true
        window.backgroundColor = nil
        let controller = UIViewController()
        controller.view = ExternalWindowsCanvas()
        window.rootViewController = controller
        self.window = window
        window.isHidden = false
    }

    func sceneDidDisconnect(_ scene: UIScene) {
        if let canvas = window?.rootViewController?.view as? ExternalWindowsCanvas {
            WinIOSBridge.shared.unbindExternalMetalLayerIfCurrent(canvas.metalLayer)
        }
        window = nil
    }
}

private final class ExternalWindowsCanvas: UIView {
    override class var layerClass: AnyClass { CAMetalLayer.self }
    var metalLayer: CAMetalLayer { layer as! CAMetalLayer }

    override init(frame: CGRect) {
        super.init(frame: frame)
        // One opaque layer over the whole monitor, pixel for pixel. Anything
        // else on the screen, even a background behind this, gives the system
        // a reason to combine them first, which costs a refresh.
        isOpaque = true
        backgroundColor = nil
        isUserInteractionEnabled = false
        metalLayer.isOpaque = true
        metalLayer.presentsWithTransaction = false
        metalLayer.device = MTLCreateSystemDefaultDevice()
        metalLayer.pixelFormat = .bgra8Unorm
        metalLayer.framebufferOnly = true
        metalLayer.contentsGravity = .resizeAspect
        metalLayer.name = "monitor" // presented as Windows flips, see fb_metal.m
        NotificationCenter.default.addObserver(self, selector: #selector(screenModeChanged),
                                               name: UIScreen.modeDidChangeNotification, object: nil)
    }

    required init?(coder: NSCoder) { nil }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        if window != nil {
            resizeDrawable()
            WinIOSBridge.shared.bindExternalMetalLayer(metalLayer)
        } else {
            WinIOSBridge.shared.unbindExternalMetalLayerIfCurrent(metalLayer)
        }
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        resizeDrawable()
    }

    @objc private func screenModeChanged(_ note: Notification) {
        guard let changed = note.object as? UIScreen, changed === window?.windowScene?.screen else { return }
        resizeDrawable()
    }

    private func resizeDrawable() {
        guard let display = window?.windowScene?.screen, !bounds.isEmpty else { return }
        let mode = display.currentMode?.size ?? display.nativeBounds.size
        guard mode.width > 0, mode.height > 0 else { return }
        let factor = min(1, 3840 / mode.width, 2160 / mode.height)
        let pixels = CGSize(width: floor(mode.width * factor / 2) * 2,
                            height: floor(mode.height * factor / 2) * 2)
        guard pixels.width >= 640, pixels.height >= 480 else { return }
        metalLayer.contentsScale = pixels.width / bounds.width
        guard pixels != metalLayer.drawableSize else { return }
        metalLayer.drawableSize = pixels
        WinIOSBridge.shared.bindExternalMetalLayer(metalLayer)
    }
}

@available(iOS 27, *)
struct LocalExternalDisplayRegistration: UIViewControllerRepresentable {
    func makeUIViewController(context: Context) -> RegistrationController { RegistrationController() }
    func updateUIViewController(_ controller: RegistrationController, context: Context) {}

    static func dismantleUIViewController(_ controller: RegistrationController, coordinator: ()) {
        controller.unregister()
    }

    final class RegistrationController: UIViewController {
        override var prefersPointerLocked: Bool {
            WinIOSBridge.shared.isVMRunning && WinIOSBridge.shared.hasExternalDisplay &&
            WinIOSBridge.shared.usesExternalDisplay &&
            (UserDefaults.standard.object(forKey: "windows.dockInput") as? Bool ?? true)
        }
        #if WINDOWSIOS_SDK26
        private var registration: AnyObject?
        #else
        private var registration: UISceneAccessoryRegistration?
        #endif

        override func viewDidAppear(_ animated: Bool) {
            super.viewDidAppear(animated)
            guard registration == nil else { return }
            let configuration = UISceneConfiguration(name: "Windows External Display", sessionRole: .windowExternalDisplayNonInteractive)
            configuration.delegateClass = LocalExternalDisplayDelegate.self
            #if WINDOWSIOS_SDK26
            registration = win_register_external(self, configuration) as AnyObject?
            #else
            registration = registerSceneAccessory(.externalNonInteractive(sceneConfiguration: configuration))
            #endif
        }

        func unregister() {
            #if WINDOWSIOS_SDK26
            if let registration { win_unregister_external(self, registration) }
            #else
            if let registration { unregisterSceneAccessory(registration) }
            #endif
            registration = nil
        }
    }
}
