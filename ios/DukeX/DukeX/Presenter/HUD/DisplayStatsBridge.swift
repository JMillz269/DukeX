import Darwin
import CoreGraphics
import Foundation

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
    private typealias SetTick = @convention(c) (Double, Double) -> Void
    private var setTick: SetTick?
    private var lastTickResolveAttempt: CFTimeInterval = 0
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
    /* Each display link tick, so the renderer can present on the ticks */
    func setDisplayTick(timestamp: CFTimeInterval, targetTimestamp: CFTimeInterval) {
        if setTick == nil {
            // At most once a second until the core is loaded
            guard timestamp - lastTickResolveAttempt >= 1 else {
                return
            }
            lastTickResolveAttempt = timestamp
            resolve()
        }
        setTick?(timestamp, targetTimestamp)
    }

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
        if let tickSymbol = dlsym(handle, "xemu_ios_set_display_tick") {
            setTick = unsafeBitCast(tickSymbol, to: SetTick.self)
        }
        if let regionSymbol = dlsym(handle, "xemu_ios_set_display_region") {
            setRegion = unsafeBitCast(regionSymbol, to: SetRegion.self)
        }
        if let videoModeSymbol = dlsym(handle, "xemu_ios_set_console_video_mode") {
            setConsoleVideoMode = unsafeBitCast(videoModeSymbol, to: SetMode.self)
        }
    }
}
