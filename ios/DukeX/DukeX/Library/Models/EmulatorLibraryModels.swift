import Foundation
import ImageIO
import UniformTypeIdentifiers

struct LibraryFile: Identifiable, Equatable {
    enum Kind {
        case bios
        case mcpx
        case eeprom
        case hdd
        case game
        case unknown
    }

    let url: URL
    let size: Int64
    let kind: Kind
    let titleName: String?
    let titleID: String?
    let coverURL: URL?
    let customConfigURL: URL?

    var id: String { url.path }
    var fileName: String { url.lastPathComponent }
    var fallbackDisplayName: String {
        kind == .game ? url.deletingPathExtension().lastPathComponent : url.lastPathComponent
    }
    var displayName: String {
        if kind == .game, let titleName, !titleName.isEmpty {
            return titleName
        }
        return fallbackDisplayName
    }
    var libraryIdentityKey: String {
        if let titleID = titleID?.trimmingCharacters(in: .whitespacesAndNewlines),
           !titleID.isEmpty {
            return "title:\(titleID.uppercased())"
        }

        return "file:\(url.path)"
    }
    var byteCount: String { ByteCountFormatter.string(fromByteCount: size, countStyle: .file) }
}

enum GameLaunchLink {
    static let scheme = "dukex"

    static func url(for game: LibraryFile) -> URL? {
        guard let titleID = normalizedTitleID(game.titleID) else {
            return nil
        }

        var components = URLComponents()
        components.scheme = scheme
        components.host = "launch"
        components.queryItems = [
            URLQueryItem(name: "titleid", value: titleID),
            URLQueryItem(name: "title", value: game.displayName)
        ]
        return components.url
    }

    static func externalGameURL(for game: LibraryFile) -> URL? {
        guard let titleID = normalizedTitleID(game.titleID) else {
            return nil
        }

        var components = URLComponents()
        components.scheme = scheme
        components.host = "game"
        components.queryItems = [
            URLQueryItem(name: "id", value: titleID)
        ]
        return components.url
    }

    static func titleID(from url: URL) -> String? {
        guard url.scheme?.caseInsensitiveCompare(scheme) == .orderedSame else {
            return nil
        }

        let route = url.host ?? url.path.trimmingCharacters(in: CharacterSet(charactersIn: "/"))
        let queryItems = URLComponents(url: url, resolvingAgainstBaseURL: false)?.queryItems ?? []
        let titleID: String?

        switch route.lowercased() {
        case "launch":
            titleID = queryItems
                .first { $0.name.caseInsensitiveCompare("titleid") == .orderedSame }?
                .value
        case "game":
            titleID = queryItems
                .first {
                    $0.name.caseInsensitiveCompare("id") == .orderedSame ||
                        $0.name.caseInsensitiveCompare("titleid") == .orderedSame
                }?
                .value
        default:
            titleID = nil
        }

        return normalizedTitleID(titleID)
    }

    static func titleName(from url: URL) -> String? {
        guard url.scheme?.caseInsensitiveCompare(scheme) == .orderedSame else {
            return nil
        }

        let queryItems = URLComponents(url: url, resolvingAgainstBaseURL: false)?.queryItems ?? []
        let title = queryItems
            .first {
                $0.name.caseInsensitiveCompare("title") == .orderedSame ||
                    $0.name.caseInsensitiveCompare("name") == .orderedSame
            }?
            .value?
            .trimmingCharacters(in: .whitespacesAndNewlines)
        return title?.isEmpty == false ? title : nil
    }

    static func normalizedTitleID(_ value: String?) -> String? {
        guard let value else {
            return nil
        }

        let titleID = value
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .uppercased()
        guard !titleID.isEmpty else {
            return nil
        }
        return titleID
    }
}

enum XboxTitleIconCatalog {
    static func iconURL(for titleID: String?) -> URL? {
        xdbIconURL(for: titleID)
    }

    static func xdbIconURL(for titleID: String?) -> URL? {
        guard let normalizedTitleID = GameLaunchLink.normalizedTitleID(titleID),
              normalizedTitleID.count == 8,
              normalizedTitleID.allSatisfy(\.isHexDigit),
              let publisherCode = publisherCode(from: String(normalizedTitleID.prefix(4))),
              let titleNumber = Int(normalizedTitleID.suffix(4), radix: 16) else {
            return nil
        }

        let serialNumber = String(format: "%03d", titleNumber)
        return URL(string: "https://raw.githubusercontent.com/xemu-project/xdb/main/titles/\(publisherCode)/\(serialNumber)/xtimage.png")
    }

    private static func publisherCode(from hexPrefix: String) -> String? {
        guard hexPrefix.count == 4,
              let firstByte = UInt8(hexPrefix.prefix(2), radix: 16),
              let secondByte = UInt8(hexPrefix.suffix(2), radix: 16),
              let firstScalar = UnicodeScalar(UInt32(firstByte)),
              let secondScalar = UnicodeScalar(UInt32(secondByte)) else {
            return nil
        }

        guard (firstByte >= 48 && firstByte <= 57) || (firstByte >= 65 && firstByte <= 90),
              (secondByte >= 48 && secondByte <= 57) || (secondByte >= 65 && secondByte <= 90) else {
            return nil
        }
        return String(Character(firstScalar)) + String(Character(secondScalar))
    }
}

enum GameLibraryExportLink {
    struct Response {
        let callbackURL: URL
        let gameCount: Int
    }

    private static let callbackHost = "dukex"
    private static let coverJPEGQuality = 0.7

    static func callbackScheme(from url: URL) -> String? {
        guard url.scheme?.caseInsensitiveCompare(GameLaunchLink.scheme) == .orderedSame else {
            return nil
        }

        let route = url.host ?? url.path.trimmingCharacters(in: CharacterSet(charactersIn: "/"))
        guard route.caseInsensitiveCompare("gameInfo") == .orderedSame else {
            return nil
        }

        let scheme = URLComponents(url: url, resolvingAgainstBaseURL: false)?
            .queryItems?
            .first { $0.name.caseInsensitiveCompare("scheme") == .orderedSame }?
            .value?
            .trimmingCharacters(in: .whitespacesAndNewlines)

        guard let scheme, isValidCallbackScheme(scheme) else {
            return nil
        }

        return scheme
    }

    static func response(
        for games: [LibraryFile],
        metadata: (LibraryFile) -> GameListMetadata?,
        callbackScheme: String
    ) -> Response? {
        guard isValidCallbackScheme(callbackScheme) else {
            return nil
        }

        let exportedGames = games.compactMap { exportedGame(from: $0, metadata: metadata($0)) }
        guard let payload = encodedPayload(for: exportedGames) else {
            return nil
        }

        var components = URLComponents()
        components.scheme = callbackScheme
        components.host = callbackHost
        components.queryItems = [
            URLQueryItem(name: "games", value: payload)
        ]

        guard let callbackURL = components.url else {
            return nil
        }

        return Response(callbackURL: callbackURL, gameCount: exportedGames.count)
    }

    private static func exportedGame(from game: LibraryFile, metadata: GameListMetadata?) -> ExportedGame? {
        guard let titleID = GameLaunchLink.normalizedTitleID(game.titleID) else {
            return nil
        }

        let metadataTitle = metadata?.title.trimmingCharacters(in: .whitespacesAndNewlines)
        let titleName = metadataTitle?.isEmpty == false ? metadataTitle! : game.displayName

        return ExportedGame(
            id: titleID,
            titleName: titleName,
            titleId: titleID,
            developer: metadata?.studio.trimmingCharacters(in: .whitespacesAndNewlines) ?? "",
            version: "1.0",
            iconData: iconData(for: game)
        )
    }

    private static func encodedPayload(for games: [ExportedGame]) -> String? {
        let encoder = JSONEncoder()
        encoder.outputFormatting = .withoutEscapingSlashes
        guard let data = try? encoder.encode(games) else {
            return nil
        }

        return base64URLEncode(data)
    }

    /// Inverse of ManicEMU `GameScheme.base64URLDecode`. Query strings treat `+` as space and `/` is not URL-safe.
    private static func base64URLEncode(_ data: Data) -> String {
        data.base64EncodedString()
            .replacingOccurrences(of: "+", with: "-")
            .replacingOccurrences(of: "/", with: "_")
            .trimmingTrailingBase64Padding()
    }

    private static func iconData(for game: LibraryFile) -> Data? {
        guard let coverURL = game.coverURL,
              let source = CGImageSourceCreateWithURL(coverURL as CFURL, nil),
              let image = CGImageSourceCreateImageAtIndex(source, 0, nil) else {
            return nil
        }

        let jpeg = NSMutableData()
        guard let destination = CGImageDestinationCreateWithData(
            jpeg,
            UTType.jpeg.identifier as CFString,
            1,
            nil
        ) else {
            return nil
        }

        let destinationOptions: [CFString: Any] = [
            kCGImageDestinationLossyCompressionQuality: coverJPEGQuality
        ]
        CGImageDestinationAddImage(destination, image, destinationOptions as CFDictionary)
        guard CGImageDestinationFinalize(destination) else {
            return nil
        }

        return jpeg as Data
    }

    private static func isValidCallbackScheme(_ scheme: String) -> Bool {
        guard let first = scheme.unicodeScalars.first,
              CharacterSet.letters.contains(first) else {
            return false
        }

        let allowedCharacters = CharacterSet(charactersIn: "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-.")
        return scheme.unicodeScalars.allSatisfy { allowedCharacters.contains($0) }
    }

    /// Matches ManicEMU `GameScheme`; `id` must equal `titleId`.
    private struct ExportedGame: Encodable {
        let id: String
        let titleName: String
        let titleId: String
        let developer: String
        let version: String
        let iconData: Data?
    }
}

private extension String {
    func trimmingTrailingBase64Padding() -> String {
        var value = self
        while value.hasSuffix("=") {
            value.removeLast()
        }
        return value
    }
}

enum SkinPackageFormat {
    static let fileExtensions = ["manicskin", "deltaskin", "gammaskin"]
    static let readableFileExtensions = ".manicskin, .deltaskin, or .gammaskin"

    static var allowedContentTypes: [UTType] {
        fileExtensions.map { UTType(filenameExtension: $0) }.compactMap { $0 }
    }

    static func isSupportedPackage(_ url: URL) -> Bool {
        isSupportedExtension(url.pathExtension)
    }

    static func isSupportedExtension(_ pathExtension: String) -> Bool {
        fileExtensions.contains {
            pathExtension.caseInsensitiveCompare($0) == .orderedSame
        }
    }

    static func fileExtension(for url: URL) -> String {
        fileExtensions.first {
            url.pathExtension.caseInsensitiveCompare($0) == .orderedSame
        } ?? fileExtensions[0]
    }
}

enum ImportTarget: String, Identifiable {
    case systemFiles
    case games
    case skins

    var id: String { rawValue }

    var allowedTypes: [UTType] {
        switch self {
        case .systemFiles:
            return [
                UTType(filenameExtension: "bin"),
                UTType(filenameExtension: "qcow2"),
                UTType(filenameExtension: "qcow"),
                UTType(filenameExtension: "img"),
                UTType(filenameExtension: "raw"),
                UTType(filenameExtension: "hdd"),
                .data
            ].compactMap { $0 }
        case .games:
            return [
                UTType(filenameExtension: "xiso"),
                UTType(filenameExtension: "iso"),
                .diskImage,
                .data,
                .item
            ].compactMap { $0 }
        case .skins:
            return SkinPackageFormat.allowedContentTypes + [.item]
        }
    }
}

enum GameLibraryColumnCount: Int, CaseIterable, Identifiable {
    case two = 2
    case three = 3
    case four = 4

    static let portraitDefaultsKey = "DukeXPortraitGameLibraryColumnCount"
    static let landscapeDefaultsKey = "DukeXLandscapeGameLibraryColumnCount"
    private static let legacyDefaultsKey = "DukeXGameLibraryColumnCount"

    static let portraitOptions: [GameLibraryColumnCount] = [.two, .three]
    static let landscapeOptions: [GameLibraryColumnCount] = [.three, .four]

    var id: Int { rawValue }
    var columnCount: Int { rawValue }

    static var currentPortrait: GameLibraryColumnCount {
        if let value = storedValue(forKey: portraitDefaultsKey, allowedValues: portraitOptions) {
            return value
        }

        return storedValue(forKey: legacyDefaultsKey, allowedValues: portraitOptions) ?? .two
    }

    static var currentLandscape: GameLibraryColumnCount {
        storedValue(forKey: landscapeDefaultsKey, allowedValues: landscapeOptions) ?? .three
    }

    var title: String {
        switch self {
        case .two:
            return "2 Columns"
        case .three:
            return "3 Columns"
        case .four:
            return "4 Columns"
        }
    }

    private static func storedValue(forKey key: String,
                                    allowedValues: [GameLibraryColumnCount]) -> GameLibraryColumnCount? {
        guard UserDefaults.standard.object(forKey: key) != nil else {
            return nil
        }

        let value = GameLibraryColumnCount(rawValue: UserDefaults.standard.integer(forKey: key))
        guard let value, allowedValues.contains(value) else {
            return nil
        }
        return value
    }
}

enum TouchHapticFeedbackLevel: String, CaseIterable, Identifiable {
    case off
    case low
    case medium
    case high

    static let defaultsKey = "DukeXTouchHapticFeedbackLevel"

    var id: String { rawValue }

    static var current: TouchHapticFeedbackLevel {
        let rawValue = UserDefaults.standard.string(forKey: defaultsKey) ?? TouchHapticFeedbackLevel.medium.rawValue
        return TouchHapticFeedbackLevel(rawValue: rawValue) ?? .medium
    }

    var title: String {
        switch self {
        case .off:
            return "Off"
        case .low:
            return "Low"
        case .medium:
            return "Medium"
        case .high:
            return "High"
        }
    }
}

struct UserMessage: Identifiable {
    let id = UUID()
    let title: String
    let detail: String
}

enum RuntimeJITMode: String {
    case wxReprotection
    case universalJS

    static var current: RuntimeJITMode {
        if #available(iOS 26.0, *) {
            return .universalJS
        }
        return .wxReprotection
    }

    var title: String {
        switch self {
        case .wxReprotection:
            return "W^X reprotection"
        case .universalJS:
            return "Universal.js"
        }
    }

    var systemImage: String {
        switch self {
        case .wxReprotection:
            return "lock.rotation"
        case .universalJS:
            return "bolt.horizontal.circle.fill"
        }
    }

    var environmentValue: String {
        switch self {
        case .wxReprotection:
            return "wx-reprotection"
        case .universalJS:
            return "universal-js"
        }
    }

    var usesUniversalJS: Bool {
        self == .universalJS
    }

    var stikDebugScriptName: String? {
        switch self {
        case .wxReprotection:
            return nil
        case .universalJS:
            return "Universal.js"
        }
    }
}

enum UniversalJITSupport {
    static var currentMode: RuntimeJITMode {
        RuntimeJITMode.current
    }

    static var requiresUniversalJS: Bool {
        currentMode.usesUniversalJS
    }

    static func effectiveEnabled(for setting: Bool) -> Bool {
        setting && requiresUniversalJS
    }

    static func environmentValue(for setting: Bool) -> String {
        effectiveEnabled(for: setting) ? "1" : "0"
    }

    static func requiresJITHandoff(for setting: Bool) -> Bool {
        switch currentMode {
        case .wxReprotection:
            return true
        case .universalJS:
            return setting
        }
    }
}

struct FolderStorageUsage: Equatable {
    struct Folder: Equatable {
        static let zero = Folder(byteCount: 0)

        let byteCount: Int64

        var displayText: String {
            ByteCountFormatter.string(fromByteCount: byteCount, countStyle: .file)
        }
    }

    static let empty = FolderStorageUsage(bios: .zero, roms: .zero, covers: .zero)

    let bios: Folder
    let roms: Folder
    let covers: Folder
}

struct NetworkSettings {
    static let insigniaDNSServer = "46.101.64.175"
    static let defaultHostPort = "3074"
    static let defaultGuestPort = "3074"
    static let defaultProtocol = "udp"

    let forceInsigniaNAT: Bool
    let dnsServer: String
    let hostPort: String
    let guestPort: String
    let portProtocol: String

    var effectiveDNSServer: String? {
        if forceInsigniaNAT {
            return Self.insigniaDNSServer
        }

        let trimmed = dnsServer.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    var effectiveHostPort: Int {
        Self.portValue(hostPort, fallback: Int(Self.defaultHostPort) ?? 3074)
    }

    var effectiveGuestPort: Int {
        Self.portValue(guestPort, fallback: Int(Self.defaultGuestPort) ?? 3074)
    }

    var effectivePortProtocol: String {
        let normalized = portProtocol.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return normalized == "tcp" ? "tcp" : "udp"
    }

    private static func portValue(_ value: String, fallback: Int) -> Int {
        let trimmed = value.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let port = Int(trimmed), (1...65_535).contains(port) else {
            return fallback
        }
        return port
    }
}

enum TBCacheSize: Int, CaseIterable, Identifiable {
    case mb64 = 64
    case mb128 = 128
    case mb256 = 256

    var id: Int { rawValue }

    static let defaultsKey = "DukeXTBCacheSizeMB"

    static var current: TBCacheSize {
        let storedValue = UserDefaults.standard.integer(forKey: defaultsKey)
        return TBCacheSize(rawValue: storedValue) ?? .mb64
    }

    var title: String {
        "\(rawValue) MB"
    }

    var launchArgumentValue: String {
        String(rawValue)
    }
}

enum LaunchPlanError: LocalizedError {
    case missing(String)

    var errorDescription: String? {
        switch self {
        case .missing(let name):
            return "\(name) is missing."
        }
    }
}

/// xemu's Display > Aspect Ratio. Auto follows the game's widescreen signal.
enum DisplayAspectMode: String, CaseIterable, Identifiable {
    case auto
    case standard
    case widescreen
    case native

    var id: String { rawValue }

    static let defaultsKey = "DukeXDisplayAspectMode"

    static var current: DisplayAspectMode {
        let rawValue = UserDefaults.standard.string(forKey: defaultsKey) ?? DisplayAspectMode.auto.rawValue
        return DisplayAspectMode(rawValue: rawValue) ?? .auto
    }

    var title: String {
        switch self {
        case .auto:
            return "Auto"
        case .standard:
            return "4:3"
        case .widescreen:
            return "16:9"
        case .native:
            return "Native"
        }
    }

    var detail: String {
        switch self {
        case .auto:
            return "16:9 when the game outputs widescreen, otherwise 4:3."
        case .standard:
            return "Always 4:3 (standard)."
        case .widescreen:
            return "Always 16:9 (widescreen). The game must also be set to widescreen to look right."
        case .native:
            return "The shape of the game's framebuffer, for example 640x480."
        }
    }

    /// XEMU_IOS_PRESENTER_ASPECT
    var environmentValue: String {
        switch self {
        case .auto:
            return "auto"
        case .standard:
            return "4:3"
        case .widescreen:
            return "16:9"
        case .native:
            return "native"
        }
    }

    /// xemu_ios_set_display_aspect
    var coreValue: CInt {
        switch self {
        case .auto:
            return 0
        case .standard:
            return 1
        case .widescreen:
            return 2
        case .native:
            return 3
        }
    }

    var next: DisplayAspectMode {
        let all = Self.allCases
        return all[(all.firstIndex(of: self)! + 1) % all.count]
    }
}

/// xemu's Display > Fit: Scale keeps the aspect ratio, Stretch fills the screen.
enum DisplayFitMode: String, CaseIterable, Identifiable {
    case scale
    case stretch

    var id: String { rawValue }

    static let defaultsKey = "DukeXDisplayFitMode"

    static var current: DisplayFitMode {
        let rawValue = UserDefaults.standard.string(forKey: defaultsKey) ?? DisplayFitMode.scale.rawValue
        return DisplayFitMode(rawValue: rawValue) ?? .scale
    }

    var title: String {
        switch self {
        case .scale:
            return "Scale"
        case .stretch:
            return "Stretch"
        }
    }

    var detail: String {
        switch self {
        case .scale:
            return "As large as fits, keeping the aspect ratio (black bars where needed)."
        case .stretch:
            return "Fills the whole game area; the picture is distorted if its shape differs."
        }
    }

    /// XEMU_IOS_PRESENTER_FIT
    var environmentValue: String { rawValue }

    /// xemu_ios_set_display_fit
    var coreValue: CInt {
        switch self {
        case .scale:
            return 0
        case .stretch:
            return 1
        }
    }

    var next: DisplayFitMode {
        self == .scale ? .stretch : .scale
    }
}

extension Notification.Name {
    /// Posted after DisplayAspectMode / DisplayFitMode change outside Settings
    static let dukeXDisplayFramingChanged = Notification.Name("DukeXDisplayFramingChanged")
}

/// Internal rendering resolution, as a multiple of the game's own.
enum ResolutionScale: Int, CaseIterable, Identifiable {
    case one = 1
    case oneAndHalf = 15
    case two = 2
    case three = 3

    var id: Int { rawValue }

    static let defaultsKey = "DukeXResolutionScale"

    static var current: ResolutionScale {
        ResolutionScale(rawValue: UserDefaults.standard.integer(forKey: defaultsKey)) ?? .one
    }

    var title: String {
        "\(environmentValue)x"
    }

    /// XEMU_IOS_METAL_SCALE
    var environmentValue: String {
        self == .oneAndHalf ? "1.5" : String(rawValue)
    }
}

/// How many pixels per point the final picture is presented with. The game is
/// drawn at its own size and stretched to the screen, so a lower cap makes the
/// last GPU pass cheaper (less heat); the display hardware does the stretching.
/// Read once per app run: the layer's size is set both here and in the core,
/// and the two must agree.
enum PresentScaleCap: Int, CaseIterable, Identifiable {
    case native = 0
    case two = 2
    case oneAndHalf = 15
    case one = 1

    var id: Int { rawValue }

    static let defaultsKey = "DukeXPresentScaleCap"

    /// The value this app run uses, read on first use.
    static let launchValue: PresentScaleCap =
        PresentScaleCap(rawValue: UserDefaults.standard.integer(forKey: defaultsKey)) ?? .native

    static var current: PresentScaleCap {
        PresentScaleCap(rawValue: UserDefaults.standard.integer(forKey: defaultsKey)) ?? .native
    }

    var title: String {
        self == .native ? "Native" : "\(environmentValue)x"
    }

    /// XEMU_IOS_PRESENT_SCALE_CAP (0 = the screen's own scale)
    var environmentValue: String {
        switch self {
        case .native: return "0"
        case .oneAndHalf: return "1.5"
        default: return String(rawValue)
        }
    }

    /// Pixels per point for a screen of the given scale.
    func effectiveScale(screenScale: CGFloat) -> CGFloat {
        guard self != .native, let cap = Double(environmentValue), CGFloat(cap) < screenScale else {
            return screenScale
        }
        return CGFloat(cap)
    }
}

/// Which background threads run at utility priority, which lets iOS put them
/// on the efficiency cores. XEMU_IOS_LOW_QOS (bit 1: shaders, bit 2: audio).
/// Which Metal backend the renderer uses. XEMU_IOS_METAL_API.
enum MetalRendererMode: Int, CaseIterable, Identifiable {
    case classic = 0
    case automatic = 1
    case metal4 = 2

    var id: Int { rawValue }

    static let defaultsKey = "DukeXMetalRendererMode"

    static var current: MetalRendererMode {
        // integer(forKey:) gives 0, which is Classic, when nothing was chosen
        guard let stored = UserDefaults.standard.object(forKey: defaultsKey) as? Int else {
            return .automatic
        }
        return MetalRendererMode(rawValue: stored) ?? .automatic
    }

    var title: String {
        switch self {
        case .classic: return "Classic"
        case .automatic: return "Automatic"
        case .metal4: return "Metal 4"
        }
    }

    var environmentValue: String {
        switch self {
        case .classic: return "classic"
        case .automatic: return "auto"
        case .metal4: return "4"
        }
    }
}

/// Which command queue the Metal 4 backend presents frames on.
/// XEMU_IOS_METAL4_PRESENT_QUEUE.
enum Metal4PresentPath: Int, CaseIterable, Identifiable {
    case plain = 0
    case metal4 = 1
    case metal4WhenDone = 2

    var id: Int { rawValue }

    static let defaultsKey = "DukeXMetal4PresentPath"

    static var current: Metal4PresentPath {
        Metal4PresentPath(rawValue: UserDefaults.standard.integer(forKey: defaultsKey)) ?? .plain
    }

    var title: String {
        switch self {
        case .plain: return "Plain"
        case .metal4: return "Metal 4"
        case .metal4WhenDone: return "Metal 4 Wait"
        }
    }

    var environmentValue: String {
        switch self {
        case .plain: return "plain"
        case .metal4: return "metal4"
        case .metal4WhenDone: return "metal4-done"
        }
    }
}

enum EfficiencyThreadsMode: Int, CaseIterable, Identifiable {
    case off = 0
    case shaders = 1
    case audio = 2
    case shadersAndAudio = 3

    var id: Int { rawValue }

    static let defaultsKey = "DukeXEfficiencyThreadsMode"

    static var current: EfficiencyThreadsMode {
        EfficiencyThreadsMode(rawValue: UserDefaults.standard.integer(forKey: defaultsKey)) ?? .off
    }

    var title: String {
        switch self {
        case .off: return "Off"
        case .shaders: return "Shaders"
        case .audio: return "Audio"
        case .shadersAndAudio: return "Both"
        }
    }

    var environmentValue: String { String(rawValue) }
}

/// The Xbox's own TV setting (dashboard: Normal / Letterbox / Widescreen),
/// stored in the EEPROM. Games read it when they start; widescreen games then
/// render 16:9. As Saved leaves the EEPROM as it is.
enum ConsoleVideoMode: String, CaseIterable, Identifiable {
    case asSaved
    case normal
    case letterbox
    case widescreen

    var id: String { rawValue }

    static let defaultsKey = "DukeXConsoleVideoMode"

    static var current: ConsoleVideoMode {
        let rawValue = UserDefaults.standard.string(forKey: defaultsKey) ?? ConsoleVideoMode.asSaved.rawValue
        return ConsoleVideoMode(rawValue: rawValue) ?? .asSaved
    }

    var title: String {
        switch self {
        case .asSaved:
            return "As Saved"
        case .normal:
            return "Normal"
        case .letterbox:
            return "Letterbox"
        case .widescreen:
            return "Widescreen"
        }
    }

    var detail: String {
        switch self {
        case .asSaved:
            return "Uses the setting saved on the emulated Xbox (changeable in the Xbox dashboard)."
        case .normal:
            return "Games render for a 4:3 TV."
        case .letterbox:
            return "Games that support it show 16:9 content with black bars on a 4:3 picture."
        case .widescreen:
            return "Games that support it render 16:9. Pair it with Aspect Ratio Auto or 16:9."
        }
    }

    /// XEMU_IOS_CONSOLE_VIDEO_MODE
    var environmentValue: String {
        switch self {
        case .asSaved:
            return "saved"
        case .normal:
            return "normal"
        case .letterbox:
            return "letterbox"
        case .widescreen:
            return "widescreen"
        }
    }

    /// xemu_ios_set_console_video_mode
    var coreValue: CInt {
        switch self {
        case .asSaved:
            return 0
        case .normal:
            return 1
        case .letterbox:
            return 2
        case .widescreen:
            return 3
        }
    }
}
