import Darwin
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
        if let videoModeSymbol = dlsym(handle, "xemu_ios_set_console_video_mode") {
            setConsoleVideoMode = unsafeBitCast(videoModeSymbol, to: SetMode.self)
        }
    }
}
