import Darwin
import CoreGraphics
import Foundation
import UIKit

final class XemuDisplayStatsBridge {
    static let shared = XemuDisplayStatsBridge()

    private typealias CopyDisplayStats = @convention(c) (UnsafeMutableRawPointer?) -> CInt
    private var copyDisplayStats: CopyDisplayStats?

    func sample() -> DukeXDisplayStats? {
        if copyDisplayStats == nil {
            resolve()
        }

        guard let copyDisplayStats else {
            return nil
        }

        var stats = DukeXDisplayStats()
        let copied = withUnsafeMutablePointer(to: &stats) { pointer in
            copyDisplayStats(UnsafeMutableRawPointer(pointer))
        }
        guard copied != 0 else {
            return nil
        }
        return stats
    }

    private func resolve() {
        guard let frameworksURL = Bundle.main.privateFrameworksURL else {
            return
        }

        let coreURL = frameworksURL.appendingPathComponent("libxemu-ios-core.dylib")
        guard let handle = dlopen(coreURL.path, RTLD_NOW | RTLD_LOCAL),
              let symbol = dlsym(handle, "xemu_ios_copy_display_stats") else {
            return
        }

        copyDisplayStats = unsafeBitCast(symbol, to: CopyDisplayStats.self)
    }
}

/// Sends the Display aspect ratio and fit settings to a running core, so they
/// change at once, as in xemu. At launch the core reads them from
/// XEMU_IOS_PRESENTER_ASPECT / XEMU_IOS_PRESENTER_FIT instead.
final class XemuDisplayFramingBridge {
    static let shared = XemuDisplayFramingBridge()

    private typealias SetMode = @convention(c) (CInt) -> Void
    private typealias SetRegion = @convention(c) (Float, Float, Float, Float) -> Void
    private var setRegion: SetRegion?
    private var setAspect: SetMode?
    private var setFit: SetMode?
    private var setConsoleVideoMode: SetMode?

    func apply() {
        if setAspect == nil || setFit == nil {
            resolve()
        }
        guard let setAspect, let setFit else {
            return
        }
        setAspect(DisplayAspectMode.current.coreValue)
        setFit(DisplayFitMode.current.coreValue)
        // Takes effect at the next machine reset (restart or game switch)
        setConsoleVideoMode?(ConsoleVideoMode.current.coreValue)
    }

    /*
     * Where the game is drawn inside the full-screen layer, as fractions of
     * the layer (top left origin); nil for the whole layer.
     */
    func setDisplayRegion(_ region: CGRect?) {
        desiredRegion = region
        pushRegion()
    }

    private var desiredRegion: CGRect?
    private var regionRetryScheduled = false

    /* The presenter lays out before the core is loaded: retry until it is. */
    private func pushRegion() {
        if setRegion == nil {
            resolve()
        }
        guard let setRegion else {
            // A core that is not loaded yet starts with the whole layer
            if desiredRegion != nil, !regionRetryScheduled {
                regionRetryScheduled = true
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak self] in
                    self?.regionRetryScheduled = false
                    self?.pushRegion()
                }
            }
            return
        }
        let region = desiredRegion
        if let region, region.width > 0, region.height > 0 {
            setRegion(Float(region.minX), Float(region.minY),
                      Float(region.width), Float(region.height))
        } else {
            setRegion(0, 0, 0, 0)
        }
    }

    private func resolve() {
        guard let frameworksURL = Bundle.main.privateFrameworksURL else {
            return
        }

        // Only a core that is already loaded: never load it from here.
        let coreURL = frameworksURL.appendingPathComponent("libxemu-ios-core.dylib")
        guard let handle = dlopen(coreURL.path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD),
              let aspectSymbol = dlsym(handle, "xemu_ios_set_display_aspect"),
              let fitSymbol = dlsym(handle, "xemu_ios_set_display_fit") else {
            return
        }

        setAspect = unsafeBitCast(aspectSymbol, to: SetMode.self)
        setFit = unsafeBitCast(fitSymbol, to: SetMode.self)
        if let regionSymbol = dlsym(handle, "xemu_ios_set_display_region") {
            setRegion = unsafeBitCast(regionSymbol, to: SetRegion.self)
        }
        if let videoModeSymbol = dlsym(handle, "xemu_ios_set_console_video_mode") {
            setConsoleVideoMode = unsafeBitCast(videoModeSymbol, to: SetMode.self)
        }
    }
}

/// When a screenshot is taken, has the core log how it draws the next frame, so
/// that a picture of something drawn wrong comes with what is needed to find it.
/// The first time in a run it also logs one frame of the sound DSP.
final class XemuFrameTraceBridge {
    static let shared = XemuFrameTraceBridge()

    private typealias TraceFrame = @convention(c) () -> Void
    private var observer: NSObjectProtocol?

    func start() {
        guard observer == nil else {
            return
        }
        observer = NotificationCenter.default.addObserver(
            forName: UIApplication.userDidTakeScreenshotNotification,
            object: nil,
            queue: .main
        ) { _ in
            XemuFrameTraceBridge.traceFrame()
        }
    }

    private static func traceFrame() {
        guard let frameworksURL = Bundle.main.privateFrameworksURL else {
            return
        }

        // Only a core that is already loaded: never load it from here.
        let coreURL = frameworksURL.appendingPathComponent("libxemu-ios-core.dylib")
        guard let handle = dlopen(coreURL.path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD) else {
            return
        }
        for name in ["xemu_ios_trace_frame", "xemu_ios_trace_dsp"] {
            if let symbol = dlsym(handle, name) {
                unsafeBitCast(symbol, to: TraceFrame.self)()
            }
        }
    }
}
