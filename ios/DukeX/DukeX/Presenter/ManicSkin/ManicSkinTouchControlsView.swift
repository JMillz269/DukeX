import CoreGraphics
import Darwin
import CoreHaptics
import GameController
import QuartzCore
import UIKit

final class ManicSkinTouchControlsView: UIView {
    var onMenuRequested: (() -> Void)?
    var onGameViewportFrameChanged: ((CGRect?) -> Void)?
    var onTouchControlsModeChanged: ((Bool) -> Void)?

    var isTouchSkinActive: Bool {
        touchControlsActive && !isHidden && alpha > 0.01
    }

    var activeGameViewportFrame: CGRect? {
        isTouchSkinActive ? resolvedRepresentation?.screenFrame : nil
    }

    private(set) var lastDirectTouchDeliveryTime: CFTimeInterval = 0
    private var lastTouchDelayLogTime: TimeInterval = 0
    /* How late touches reached us since the last log line, in seconds */
    private var touchDelayWindowStart: TimeInterval = 0
    private var touchDelayCount = 0
    private var touchDelayOver30 = 0
    private var touchDelaySum: TimeInterval = 0
    private var touchDelayMax: TimeInterval = 0
    private var touchLiftCount = 0
    private var touchLiftDelayMax: TimeInterval = 0
    private var touchMissedLifts = 0

    private let skin: ManicSkin
    private let portraitSkin: ManicSkin?
    private let landscapeSkin: ManicSkin?
    private let previewMode: Bool
    private let previewOrientation: ManicSkinPreviewOrientation?
    private let controllerBridge: ManicSkinVirtualControllerBridge
    private let hapticFeedbackPerformer = TouchHapticFeedbackPerformer.shared
    private let backgroundImageView = UIImageView()

    /*
     * The renderer draws the artwork into the game frame ("Touch Controls:
     * Draw in Game Image"); the image views then stay hidden and only hit
     * testing happens here. Decided at each layout.
     */
    private var drawsInGameImage = false
    /* Layer ids in the renderer: 0 background, then one per item view */
    private var itemLayerIDs: [Int: Int32] = [:]
    private static let itemRestAlpha: Float = 0.94
    /*
     * The renderer shows a button's look as it is at each frame, so a tap
     * shorter than a frame could show no press at all (UIKit's 0.08 s
     * animation used to show one anyway). Keep the pressed look this long.
     */
    private static let minimumPressedLook: TimeInterval = 0.1
    private var pressedLookSince: [Int: CFTimeInterval] = [:]
    private var pendingReleaseLook: [Int: DispatchWorkItem] = [:]
    private var itemImageViews: [Int: UIImageView] = [:]
    private var resolvedRepresentation: ManicSkinResolvedRepresentation?
    private var lastLayoutSignature = ""
    private var controllerObservers: [NSObjectProtocol] = []
    private var activeTouches: [TouchTrackingKey: ActiveTouch] = [:]
    private var staleTouchLink: CADisplayLink?
    private var touchControlsActive = false

    init?(
        skin: ManicSkin? = ManicSkin.bundledDefault(),
        portraitSkin: ManicSkin? = nil,
        landscapeSkin: ManicSkin? = nil,
        previewMode: Bool = false,
        previewOrientation: ManicSkinPreviewOrientation? = nil
    ) {
        guard let skin = skin ?? portraitSkin ?? landscapeSkin else {
            return nil
        }
        self.skin = skin
        self.portraitSkin = portraitSkin
        self.landscapeSkin = landscapeSkin
        self.previewMode = previewMode
        self.previewOrientation = previewOrientation
        self.controllerBridge = ManicSkinVirtualControllerBridge(publishesToCore: !previewMode)
        super.init(frame: .zero)
        configureView()
    }

    required init?(coder: NSCoder) {
        guard let skin = ManicSkin.bundledDefault() else {
            return nil
        }
        self.skin = skin
        self.portraitSkin = nil
        self.landscapeSkin = nil
        self.previewMode = false
        self.previewOrientation = nil
        self.controllerBridge = ManicSkinVirtualControllerBridge()
        super.init(coder: coder)
        configureView()
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        NativeMetalDiagnostics.log(
            "SKIN_WINDOW",
            "window=\(NativeMetalDiagnostics.objectID(window)) bounds=\(NativeMetalDiagnostics.rect(bounds)) hidden=\(isHidden ? 1 : 0) active=\(touchControlsActive ? 1 : 0)"
        )
        if window == nil {
            stopControllerObservers()
            releaseAllTouches()
            touchControlsActive = false
            isHidden = true
            isUserInteractionEnabled = false
            controllerBridge.setTouchControlsActive(false)
            onTouchControlsModeChanged?(false)
            notifyViewportChanged()
        } else {
            startControllerObservers()
            updateControllerMode(reason: "window")
        }
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        rebuildLayoutIfNeeded()
    }

    override func point(inside point: CGPoint, with event: UIEvent?) -> Bool {
        guard touchControlsActive,
              !isHidden,
              alpha > 0.01,
              let resolvedRepresentation else {
            NativeMetalDiagnostics.log(
                "SKIN_POINT_INSIDE",
                "point=\(NativeMetalDiagnostics.point(point)) hit=0 inactive=1 active=\(touchControlsActive ? 1 : 0) hidden=\(isHidden ? 1 : 0) alpha=\(String(format: "%.2f", alpha)) resolved=\(self.resolvedRepresentation == nil ? 0 : 1)"
            )
            return false
        }

        let hit = resolvedRepresentation.items.contains { effectiveHitFrame(for: $0).contains(point) }
        NativeMetalDiagnostics.log(
            "SKIN_POINT_INSIDE",
            "point=\(NativeMetalDiagnostics.point(point)) hit=\(hit ? 1 : 0) key=\(resolvedRepresentation.key) bounds=\(NativeMetalDiagnostics.rect(bounds))"
        )
        return hit
    }

    override func hitTest(_ point: CGPoint, with event: UIEvent?) -> UIView? {
        let result = super.hitTest(point, with: event)
        if event?.type == .touches {
            let resultName = result.map { "\(type(of: $0))#\(NativeMetalDiagnostics.objectID($0))" } ?? "nil"
            NativeMetalDiagnostics.log(
                "SKIN_HIT_TEST",
                "point=\(NativeMetalDiagnostics.point(point)) result=\(resultName) active=\(touchControlsActive ? 1 : 0) hidden=\(isHidden ? 1 : 0) bounds=\(NativeMetalDiagnostics.rect(bounds))"
            )
        }
        return result
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        markDirectTouchDelivery()
        NativeMetalDiagnostics.log(
            "SKIN_UIKIT_TOUCHES_BEGAN",
            "count=\(touches.count) touches=\(touches.map { NativeMetalDiagnostics.touch($0, in: self) }.joined(separator: " | "))"
        )
        for touch in touches {
            noteTouchDelay(touch)
            beginTracking(touch)
        }
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        markDirectTouchDelivery()
        NativeMetalDiagnostics.log(
            "SKIN_UIKIT_TOUCHES_MOVED",
            "count=\(touches.count) touches=\(touches.map { NativeMetalDiagnostics.touch($0, in: self) }.joined(separator: " | "))"
        )
        for touch in touches {
            noteTouchDelay(touch)
            updateTracking(touch)
        }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        markDirectTouchDelivery()
        NativeMetalDiagnostics.log(
            "SKIN_UIKIT_TOUCHES_ENDED",
            "count=\(touches.count) touches=\(touches.map { NativeMetalDiagnostics.touch($0, in: self) }.joined(separator: " | "))"
        )
        for touch in touches {
            noteTouchDelay(touch)
            endTracking(touch, cancelled: false)
        }
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        markDirectTouchDelivery()
        NativeMetalDiagnostics.log(
            "SKIN_UIKIT_TOUCHES_CANCELLED",
            "count=\(touches.count) touches=\(touches.map { NativeMetalDiagnostics.touch($0, in: self) }.joined(separator: " | "))"
        )
        for touch in touches {
            noteTouchDelay(touch)
            endTracking(touch, cancelled: true)
        }
    }

    private func markDirectTouchDelivery() {
        lastDirectTouchDeliveryTime = CACurrentMediaTime()
    }

    /// Logs how late touches reached us, every 5 s in which there were any.
    private func countTouchDelay(_ delay: TimeInterval, lifted: Bool, now: TimeInterval) {
        if now - touchDelayWindowStart >= 5 {
            if touchDelayCount > 0 {
                NSLog(
                    "DukeX touch: events=%d late_avg=%.1fms late_max=%.0fms over_30ms=%d lifts=%d lift_late_max=%.0fms missed_lifts=%d",
                    touchDelayCount,
                    touchDelaySum / Double(touchDelayCount) * 1000,
                    touchDelayMax * 1000,
                    touchDelayOver30,
                    touchLiftCount,
                    touchLiftDelayMax * 1000,
                    touchMissedLifts
                )
            }
            touchDelayWindowStart = now
            touchDelayCount = 0
            touchDelayOver30 = 0
            touchDelaySum = 0
            touchDelayMax = 0
            touchLiftCount = 0
            touchLiftDelayMax = 0
            touchMissedLifts = 0
        }

        touchDelayCount += 1
        touchDelaySum += delay
        touchDelayMax = max(touchDelayMax, delay)
        if delay > 0.03 {
            touchDelayOver30 += 1
        }
        if lifted {
            touchLiftCount += 1
            touchLiftDelayMax = max(touchLiftDelayMax, delay)
        }
    }

    /// Records in the log when touches reach us late, at most once a second.
    private func noteTouchDelay(_ touch: UITouch) {
        switch touch.phase {
        case .began, .moved, .ended, .cancelled:
            break
        default:
            return
        }
        let now = ProcessInfo.processInfo.systemUptime
        let delay = now - touch.timestamp
        countTouchDelay(delay, lifted: touch.phase == .ended || touch.phase == .cancelled, now: now)
        guard delay > 0.1, now - lastTouchDelayLogTime > 1 else {
            return
        }
        lastTouchDelayLogTime = now
        let point = touch.location(in: self)
        NSLog(
            "DukeX touch: delivered %.0f ms late, at %.0f,%.0f of %.0fx%.0f, %@",
            delay * 1000,
            point.x,
            point.y,
            bounds.width,
            bounds.height,
            touch.phase == .began ? "press" : touch.phase == .moved ? "move" : "lift"
        )
    }

    func refreshLayoutForGeometryChange(forceRebuild: Bool = false) {
        NativeMetalDiagnostics.log(
            "SKIN_REFRESH_LAYOUT",
            "force=\(forceRebuild ? 1 : 0) bounds=\(NativeMetalDiagnostics.rect(bounds)) safe=\(NativeMetalDiagnostics.insets(safeAreaInsets)) signature=\(lastLayoutSignature)"
        )
        guard hasUsableLayoutBounds else {
            NativeMetalDiagnostics.log(
                "SKIN_REFRESH_LAYOUT_SKIP",
                "reason=invalid-bounds force=\(forceRebuild ? 1 : 0) bounds=\(NativeMetalDiagnostics.rect(bounds)) signature=\(lastLayoutSignature)"
            )
            return
        }
        if forceRebuild {
            releaseAllTouches()
            lastLayoutSignature = ""
        }
        setNeedsLayout()
        layoutIfNeeded()
        notifyViewportChanged()
    }

    @discardableResult
    func handleBridgedTouch(
        phase: NativeGameplayTouchPhase,
        id: Int64,
        point: CGPoint
    ) -> Bool {
        let key = TouchTrackingKey.bridged(id)
        switch phase {
        case .began:
            return beginTracking(key: key, point: point)
        case .moved:
            return updateTracking(key: key, point: point)
        case .ended:
            return endTracking(key: key, cancelled: false)
        case .cancelled:
            return endTracking(key: key, cancelled: true)
        }
    }

    func fallbackTarget(at point: CGPoint) -> ManicSkinFallbackTarget? {
        guard let item = item(at: point) else {
            return nil
        }

        let isThumbstick: Bool
        switch item.kind {
        case .buttons, .directionalPad:
            isThumbstick = false
        case .thumbstick:
            isThumbstick = true
        }

        return ManicSkinFallbackTarget(
            itemID: item.id,
            isThumbstick: isThumbstick,
            description: describeItem(item)
        )
    }

    func boostedFallbackThumbstickPoint(
        for itemID: Int,
        at point: CGPoint,
        minimumNormalizedDistance: CGFloat = 0.72
    ) -> CGPoint? {
        guard let item = resolvedRepresentation?.items.first(where: { $0.id == itemID }),
              case .thumbstick = item.kind else {
            return nil
        }

        let center = CGPoint(x: item.frame.midX, y: item.frame.midY)
        let radius = max(min(item.frame.width, item.frame.height) * 0.5, 1)
        var dx = (point.x - center.x) / radius
        var dy = (point.y - center.y) / radius
        let length = sqrt(dx * dx + dy * dy)
        guard length > 0.001 else {
            NativeMetalDiagnostics.log(
                "SKIN_THUMBSTICK_FALLBACK_BOOST",
                "item=\(item.id) raw=\(NativeMetalDiagnostics.point(point)) adjusted=\(NativeMetalDiagnostics.point(point)) length=0.000"
            )
            return point
        }

        let minimumDistance = max(0, min(1, minimumNormalizedDistance))
        if length > 1 {
            dx /= length
            dy /= length
        } else if length < minimumDistance {
            let scale = minimumDistance / length
            dx *= scale
            dy *= scale
        }

        let adjustedPoint = CGPoint(
            x: center.x + dx * radius,
            y: center.y + dy * radius
        )
        NativeMetalDiagnostics.log(
            "SKIN_THUMBSTICK_FALLBACK_BOOST",
            "item=\(item.id) raw=\(NativeMetalDiagnostics.point(point)) adjusted=\(NativeMetalDiagnostics.point(adjustedPoint)) length=\(String(format: "%.3f", length)) minimum=\(String(format: "%.3f", minimumDistance))"
        )
        return adjustedPoint
    }

    func hasActiveBridgedTouch(id: Int64) -> Bool {
        activeTouches[.bridged(id)] != nil
    }

    @discardableResult
    func handleRawTouch(_ touch: UITouch) -> Bool {
        handleExternalTouch(touch, at: touch.location(in: self))
    }

    @discardableResult
    func handleExternalTouch(_ touch: UITouch, at point: CGPoint) -> Bool {
        noteTouchDelay(touch)
        let key = TouchTrackingKey.ui(ObjectIdentifier(touch))
        let shouldLog = touch.phase != .moved || activeTouches[key] == nil

        let handled: Bool
        switch touch.phase {
        case .began:
            handled = beginTracking(key: key, point: point, uiTouch: touch)
        case .moved:
            handled = updateTracking(key: key, point: point)
        case .ended:
            handled = endTracking(key: key, cancelled: false)
        case .cancelled:
            handled = endTracking(key: key, cancelled: true)
        case .stationary, .regionEntered, .regionMoved, .regionExited:
            handled = activeTouches[key] != nil
        @unknown default:
            handled = false
        }
        if shouldLog || !handled {
            NativeMetalDiagnostics.log(
                "SKIN_EXTERNAL_TOUCH",
                "phase=\(NativeMetalDiagnostics.phaseName(touch.phase)) point=\(NativeMetalDiagnostics.point(point)) handled=\(handled ? 1 : 0) activeTouches=\(activeTouches.count) key=\(resolvedRepresentation?.key ?? "nil")"
            )
        }
        return handled
    }

    private func configureView() {
        backgroundColor = .clear
        isHidden = true
        isUserInteractionEnabled = false
        isMultipleTouchEnabled = true
        isExclusiveTouch = false

        backgroundImageView.contentMode = .scaleToFill
        backgroundImageView.isUserInteractionEnabled = false
        addSubview(backgroundImageView)
    }

    private func startControllerObservers() {
        guard controllerObservers.isEmpty else {
            return
        }

        controllerObservers.append(NotificationCenter.default.addObserver(
            forName: .GCControllerDidConnect,
            object: nil,
            queue: .main
        ) { [weak self] notification in
            guard let self else { return }
            if let controller = notification.object as? GCController,
               self.controllerBridge.isManagedVirtualController(controller) {
                return
            }
            self.updateControllerMode(reason: "controller-connect")
        })

        controllerObservers.append(NotificationCenter.default.addObserver(
            forName: .GCControllerDidDisconnect,
            object: nil,
            queue: .main
        ) { [weak self] notification in
            guard let self else { return }
            if let controller = notification.object as? GCController,
               self.controllerBridge.isManagedVirtualController(controller) {
                return
            }
            self.updateControllerMode(reason: "controller-disconnect")
        })
    }

    private func stopControllerObservers() {
        for observer in controllerObservers {
            NotificationCenter.default.removeObserver(observer)
        }
        controllerObservers.removeAll()
    }

    private func updateControllerMode(reason: String) {
        let shouldUseTouchControls = previewMode || !controllerBridge.hasPhysicalControllerConnected()
        let modeChanged = shouldUseTouchControls != touchControlsActive
        let wasActive = isTouchSkinActive
        NativeMetalDiagnostics.log(
            "SKIN_MODE",
            "reason=\(reason) shouldUse=\(shouldUseTouchControls ? 1 : 0) modeChanged=\(modeChanged ? 1 : 0) wasActive=\(wasActive ? 1 : 0) controllers=\(GCController.controllers().count)"
        )

        touchControlsActive = shouldUseTouchControls
        isHidden = !shouldUseTouchControls
        if !previewMode {
            // Hiding this view does not hide the artwork the renderer draws.
            ManicSkinGameImageBridge.shared.setVisible(shouldUseTouchControls)
        }
        isUserInteractionEnabled = shouldUseTouchControls
        if shouldUseTouchControls {
            if modeChanged {
                controllerBridge.setTouchControlsActive(true)
                NSLog("Manic skin touch controls shown (%@)", reason)
            }
        } else {
            releaseAllTouches()
            if modeChanged {
                controllerBridge.setTouchControlsActive(false)
                NSLog("Manic skin touch controls hidden because a physical controller is connected (%@)", reason)
            }
        }
        if modeChanged || wasActive != isTouchSkinActive {
            onTouchControlsModeChanged?(isTouchSkinActive)
        }
        notifyViewportChanged()
    }

    private func rebuildLayoutIfNeeded() {
        guard hasUsableLayoutBounds else {
            NativeMetalDiagnostics.log(
                "SKIN_REBUILD_SKIP",
                "reason=invalid-bounds bounds=\(NativeMetalDiagnostics.rect(bounds)) signature=\(lastLayoutSignature)"
            )
            return
        }

        let interfaceOrientation = previewOrientation?.interfaceOrientation ?? window?.windowScene?.interfaceOrientation
        let orientationValue = interfaceOrientation?.rawValue ?? 0
        let activeSkin = skin(for: interfaceOrientation)
        let styleReferenceBounds = previewMode ? (window?.screen.bounds ?? UIScreen.main.bounds) : nil
        let styleReferenceSafeAreaInsets = previewMode ? (window?.safeAreaInsets ?? .zero) : nil
        let styleReferenceSignature = [
            styleReferenceBounds.map { "\(Int($0.width.rounded()))x\(Int($0.height.rounded()))" } ?? "runtime",
            styleReferenceSafeAreaInsets.map(NativeMetalDiagnostics.insets) ?? "runtime"
        ].joined(separator: "-")
        let signature = "\(activeSkin.baseURL.path)-\(Int(bounds.width.rounded()))x\(Int(bounds.height.rounded()))-\(safeAreaInsets)-\(traitCollection.userInterfaceIdiom.rawValue)-\(orientationValue)-\(styleReferenceSignature)"
        guard signature != lastLayoutSignature else {
            return
        }

        NativeMetalDiagnostics.log(
            "SKIN_REBUILD_START",
            "old=\(lastLayoutSignature) new=\(signature) bounds=\(NativeMetalDiagnostics.rect(bounds)) safe=\(NativeMetalDiagnostics.insets(safeAreaInsets)) orientation=\(orientationValue)"
        )
        lastLayoutSignature = signature
        guard let resolvedRepresentation = activeSkin.resolvedRepresentation(
            in: bounds,
            safeAreaInsets: safeAreaInsets,
            traitCollection: traitCollection,
            interfaceOrientation: interfaceOrientation,
            styleReferenceBounds: styleReferenceBounds,
            styleReferenceSafeAreaInsets: styleReferenceSafeAreaInsets
        ) else {
            self.resolvedRepresentation = nil
            backgroundImageView.image = nil
            clearItemViews()
            if drawsInGameImage {
                ManicSkinGameImageBridge.shared.reset()
                drawsInGameImage = false
            }
            notifyViewportChanged()
            NativeMetalDiagnostics.log("SKIN_REBUILD_RESULT", "resolved=0")
            return
        }

        self.resolvedRepresentation = resolvedRepresentation
        backgroundImageView.isHidden = false
        backgroundImageView.frame = resolvedRepresentation.skinFrame
        backgroundImageView.image = resolvedRepresentation.background.flatMap {
            ManicSkinPDFRenderer.image(
                for: $0,
                targetSize: resolvedRepresentation.skinFrame.size,
                scale: window?.screen.scale ?? UIScreen.main.scale
            )
        }

        rebuildItemViews(for: resolvedRepresentation)
        sendArtworkToRenderer()
        notifyViewportChanged()
        NativeMetalDiagnostics.log(
            "SKIN_REBUILD_RESULT",
            "resolved=1 key=\(resolvedRepresentation.key) skin=\(NativeMetalDiagnostics.rect(resolvedRepresentation.skinFrame)) screen=\(NativeMetalDiagnostics.rect(resolvedRepresentation.screenFrame ?? .zero)) items=\(resolvedRepresentation.items.count) samples=\(resolvedRepresentation.items.prefix(6).map { describeItem($0) }.joined(separator: " | "))"
        )
    }

    private func skin(for interfaceOrientation: UIInterfaceOrientation?) -> ManicSkin {
        switch interfaceOrientation {
        case .landscapeLeft, .landscapeRight:
            return landscapeSkin ?? skin
        case .portrait, .portraitUpsideDown:
            return portraitSkin ?? skin
        default:
            return bounds.width > bounds.height ? (landscapeSkin ?? skin) : (portraitSkin ?? skin)
        }
    }

    private var hasUsableLayoutBounds: Bool {
        bounds.width > 1 && bounds.height > 1
    }

    private func rebuildItemViews(for representation: ManicSkinResolvedRepresentation) {
        clearItemViews()

        let scale = window?.screen.scale ?? UIScreen.main.scale
        for item in representation.items {
            guard let asset = item.asset else {
                continue
            }
            let imageView = UIImageView(frame: item.visualFrame)
            imageView.contentMode = .scaleToFill
            imageView.isUserInteractionEnabled = false
            imageView.alpha = 0.94
            imageView.image = ManicSkinPDFRenderer.image(
                for: asset,
                targetSize: item.visualFrame.size,
                scale: scale
            )
            addSubview(imageView)
            itemImageViews[item.id] = imageView
        }
    }

    /// Draw the artwork in the game frame, or show it with UIKit.
    private func sendArtworkToRenderer() {
        let bridge = ManicSkinGameImageBridge.shared
        // The settings preview has no game frame to draw into.
        let inGame = !previewMode && ManicSkinGameImageBridge.isActive
        let wasInGame = drawsInGameImage
        drawsInGameImage = inGame
        itemLayerIDs.removeAll()
        guard inGame else {
            if wasInGame {
                bridge.reset()
            }
            return
        }

        bridge.begin()
        backgroundImageView.isHidden = true
        if let image = backgroundImageView.image {
            bridge.setImage(id: 0, image: image, frame: backgroundImageView.frame,
                            in: bounds, alpha: 1)
        }
        var nextID: Int32 = 1
        for (itemID, imageView) in itemImageViews.sorted(by: { $0.key < $1.key }) {
            imageView.isHidden = true
            guard let image = imageView.image, nextID < 64 else {
                continue
            }
            bridge.setImage(id: nextID, image: image, frame: imageView.frame,
                            in: bounds, alpha: Self.itemRestAlpha)
            itemLayerIDs[itemID] = nextID
            nextID += 1
        }
        NativeMetalDiagnostics.log(
            "SKIN_IN_GAME_IMAGE",
            "layers=\(nextID) background=\(backgroundImageView.image == nil ? 0 : 1)"
        )
    }

    /// Pressed look for the renderer, held at least minimumPressedLook.
    private func sendPressedLook(_ itemID: Int, pressed: Bool) {
        pendingReleaseLook.removeValue(forKey: itemID)?.cancel()
        if pressed {
            pressedLookSince[itemID] = CACurrentMediaTime()
            sendItemState(itemID, alpha: 0.58, scale: 0.94)
            return
        }
        let shownFor = CACurrentMediaTime() - (pressedLookSince[itemID] ?? 0)
        pressedLookSince.removeValue(forKey: itemID)
        let remaining = Self.minimumPressedLook - shownFor
        guard remaining > 0 else {
            sendItemState(itemID, alpha: 0.94, scale: 1)
            return
        }
        let release = DispatchWorkItem { [weak self] in
            self?.pendingReleaseLook.removeValue(forKey: itemID)
            self?.sendItemState(itemID, alpha: 0.94, scale: 1)
        }
        pendingReleaseLook[itemID] = release
        DispatchQueue.main.asyncAfter(deadline: .now() + remaining, execute: release)
    }

    /// The pressed / thumbstick look of an item, for the renderer.
    private func sendItemState(_ itemID: Int, alpha: CGFloat, scale: CGFloat,
                               translation: CGPoint = .zero) {
        guard drawsInGameImage, let layerID = itemLayerIDs[itemID] else {
            return
        }
        ManicSkinGameImageBridge.shared.setState(
            id: layerID, alpha: Float(alpha), scale: Float(scale),
            translation: translation, in: bounds
        )
    }

    /// Called when the presenter goes away.
    func stopDrawingInGameImage() {
        if drawsInGameImage {
            ManicSkinGameImageBridge.shared.reset()
            drawsInGameImage = false
        }
    }

    private func clearItemViews() {
        for imageView in itemImageViews.values {
            imageView.removeFromSuperview()
        }
        itemImageViews.removeAll()
    }

    private func beginTracking(_ touch: UITouch) {
        _ = beginTracking(
            key: .ui(ObjectIdentifier(touch)),
            point: touch.location(in: self),
            uiTouch: touch
        )
    }

    @discardableResult
    private func beginTracking(key: TouchTrackingKey, point: CGPoint, uiTouch: UITouch? = nil) -> Bool {
        guard touchControlsActive,
              !isHidden,
              alpha > 0.01 else {
            NativeMetalDiagnostics.log(
                "SKIN_BEGIN_FAIL",
                "reason=inactive point=\(NativeMetalDiagnostics.point(point)) active=\(touchControlsActive ? 1 : 0) hidden=\(isHidden ? 1 : 0) alpha=\(String(format: "%.2f", alpha))"
            )
            return false
        }
        guard let item = item(at: point) else {
            NativeMetalDiagnostics.log(
                "SKIN_BEGIN_FAIL",
                "reason=no-item point=\(NativeMetalDiagnostics.point(point)) key=\(resolvedRepresentation?.key ?? "nil") bounds=\(NativeMetalDiagnostics.rect(bounds)) items=\(resolvedRepresentation?.items.count ?? 0)"
            )
            return false
        }

        // A missed lift must not hold a control down forever.
        releaseStaleTouches()
        if let existing = activeTouches[key] {
            // The same touch can be delivered by more than one route.
            if existing.item.id == item.id {
                return updateTracking(key: key, point: point)
            }
            endTracking(key: key, cancelled: true)
        }

        let activeTouch = ActiveTouch(item: item, uiTouch: uiTouch, fromUIKit: uiTouch != nil)
        defer { updateStaleTouchLink() }
        NativeMetalDiagnostics.log(
            "SKIN_BEGIN",
            "point=\(NativeMetalDiagnostics.point(point)) item=\(describeItem(item)) activeTouches=\(activeTouches.count)"
        )
        switch item.kind {
        case .buttons(let inputs):
            activeTouches[key] = activeTouch
            for input in inputs {
                controllerBridge.setButtonInput(input, pressed: true)
            }
            playTouchHaptic()
            setItemPressed(item.id, pressed: true)
        case .directionalPad:
            activeTouches[key] = activeTouch
            updateDirectionalPad(item: item, key: key, point: point)
        case .thumbstick(let element):
            // One finger owns a stick. The newest one wins, except that a
            // bridged or fallback touch never displaces a real finger.
            let owners = activeTouches.filter { $0.value.thumbstickElement == element }
            if uiTouch == nil && owners.values.contains(where: { $0.fromUIKit }) {
                return true
            }
            for owner in owners.keys {
                activeTouches.removeValue(forKey: owner)
            }
            activeTouches[key] = activeTouch
            playTouchHaptic()
            updateThumbstick(item: item, element: element, point: point)
        }
        return true
    }

    private func updateTracking(_ touch: UITouch) {
        _ = updateTracking(
            key: .ui(ObjectIdentifier(touch)),
            point: touch.location(in: self)
        )
    }

    @discardableResult
    private func updateTracking(key: TouchTrackingKey, point: CGPoint) -> Bool {
        guard let activeTouch = activeTouches[key] else {
            return false
        }

        switch activeTouch.item.kind {
        case .buttons:
            break
        case .directionalPad:
            updateDirectionalPad(item: activeTouch.item, key: key, point: point)
        case .thumbstick(let element):
            updateThumbstick(item: activeTouch.item, element: element, point: point)
        }
        return true
    }

    private func endTracking(_ touch: UITouch, cancelled: Bool) {
        _ = endTracking(key: .ui(ObjectIdentifier(touch)), cancelled: cancelled)
    }

    @discardableResult
    private func endTracking(key: TouchTrackingKey, cancelled: Bool) -> Bool {
        guard let activeTouch = activeTouches.removeValue(forKey: key) else {
            NativeMetalDiagnostics.log(
                "SKIN_END_MISS",
                "cancelled=\(cancelled ? 1 : 0) activeTouches=\(activeTouches.count)"
            )
            return false
        }

        defer { updateStaleTouchLink() }
        NativeMetalDiagnostics.log(
            "SKIN_END",
            "cancelled=\(cancelled ? 1 : 0) item=\(describeItem(activeTouch.item)) activeTouches=\(activeTouches.count)"
        )
        switch activeTouch.item.kind {
        case .buttons(let inputs):
            for input in inputs {
                if isInputStillActive(input) {
                    NativeMetalDiagnostics.log(
                        "SKIN_INPUT_RELEASE_DEFER",
                        "input=\(input) reason=still-held activeTouches=\(activeTouches.count)"
                    )
                } else {
                    controllerBridge.setButtonInput(input, pressed: false)
                }
            }
            if isItemStillActive(activeTouch.item.id) {
                NativeMetalDiagnostics.log(
                    "SKIN_ITEM_VISUAL_RELEASE_DEFER",
                    "item=\(activeTouch.item.id) reason=still-held activeTouches=\(activeTouches.count)"
                )
            } else {
                setItemPressed(activeTouch.item.id, pressed: false)
            }
            if !cancelled,
               inputs.contains(ManicSkinInputMapper.menuInput),
               !isInputStillActive(ManicSkinInputMapper.menuInput) {
                onMenuRequested?()
            }
        case .directionalPad:
            for input in activeTouch.directionalInputs {
                if isInputStillActive(input) {
                    NativeMetalDiagnostics.log(
                        "SKIN_INPUT_RELEASE_DEFER",
                        "input=\(input) reason=still-held activeTouches=\(activeTouches.count)"
                    )
                } else {
                    controllerBridge.setButtonInput(input, pressed: false)
                }
            }
            if isItemStillActive(activeTouch.item.id) {
                NativeMetalDiagnostics.log(
                    "SKIN_ITEM_VISUAL_RELEASE_DEFER",
                    "item=\(activeTouch.item.id) reason=still-held activeTouches=\(activeTouches.count)"
                )
            } else {
                setItemPressed(activeTouch.item.id, pressed: false)
            }
        case .thumbstick(let element):
            if isThumbstickElementStillActive(element) {
                NativeMetalDiagnostics.log(
                    "SKIN_THUMBSTICK_RELEASE_DEFER",
                    "element=\(element) reason=still-held activeTouches=\(activeTouches.count)"
                )
            } else {
                controllerBridge.resetThumbstick(element: element)
            }
            if isItemStillActive(activeTouch.item.id) {
                NativeMetalDiagnostics.log(
                    "SKIN_ITEM_VISUAL_RELEASE_DEFER",
                    "item=\(activeTouch.item.id) reason=still-held activeTouches=\(activeTouches.count)"
                )
            } else {
                resetThumbstickVisual(activeTouch.item.id)
            }
        }
        return true
    }

    private func releaseAllTouches() {
        if activeTouches.isEmpty == false {
            NativeMetalDiagnostics.log("SKIN_RELEASE_ALL", "count=\(activeTouches.count)")
        }
        for activeTouch in activeTouches.values {
            switch activeTouch.item.kind {
            case .buttons, .directionalPad:
                setItemPressed(activeTouch.item.id, pressed: false)
            case .thumbstick:
                resetThumbstickVisual(activeTouch.item.id)
            }
        }
        activeTouches.removeAll()
        controllerBridge.releaseAllInputs()
        updateStaleTouchLink()
    }

    /// Releases controls whose finger has lifted without us being told.
    @objc private func releaseStaleTouches() {
        let stale = activeTouches.filter { $0.value.isStale }.map { $0.key }
        for key in stale {
            touchMissedLifts += 1
            let lifted = activeTouches[key]?.uiTouch?.timestamp
            NSLog(
                "DukeX touch: released a control whose touch had already ended (%.0f ms ago)",
                lifted.map { (ProcessInfo.processInfo.systemUptime - $0) * 1000 } ?? -1
            )
            endTracking(key: key, cancelled: true)
        }
    }

    /// Checks for stale touches while any control is held. A missed lift keeps
    /// a stick in its direction until then, so check often.
    private func updateStaleTouchLink() {
        if activeTouches.isEmpty {
            staleTouchLink?.invalidate()
            staleTouchLink = nil
        } else if staleTouchLink == nil {
            let link = CADisplayLink(target: self, selector: #selector(releaseStaleTouches))
            link.preferredFramesPerSecond = 20
            link.add(to: .main, forMode: .common)
            staleTouchLink = link
        }
    }

    private func updateDirectionalPad(item: ManicSkinResolvedItem, key: TouchTrackingKey, point: CGPoint) {
        let previousInputs = activeTouches[key]?.directionalInputs ?? []
        let nextInputs = directionalPadInputs(for: item, point: point)
        activeTouches[key]?.directionalInputs = nextInputs

        let newlyPressedInputs = nextInputs.subtracting(previousInputs)
        for input in newlyPressedInputs {
            controllerBridge.setButtonInput(input, pressed: true)
        }

        for input in previousInputs.subtracting(nextInputs) where !isInputStillActive(input) {
            controllerBridge.setButtonInput(input, pressed: false)
        }

        if !newlyPressedInputs.isEmpty {
            playTouchHaptic()
        }

        setItemPressed(item.id, pressed: !nextInputs.isEmpty)
        NativeMetalDiagnostics.log(
            "SKIN_DPAD_UPDATE",
            "item=\(item.id) point=\(NativeMetalDiagnostics.point(point)) inputs=\(nextInputs.sorted().joined(separator: ","))"
        )
    }

    private func directionalPadInputs(for item: ManicSkinResolvedItem, point: CGPoint) -> Set<String> {
        guard case .directionalPad(let directionalInputs) = item.kind else {
            return []
        }

        let horizontalRadius = max(item.frame.width * 0.5, 1)
        let verticalRadius = max(item.frame.height * 0.5, 1)
        let horizontal = (point.x - item.frame.midX) / horizontalRadius
        let vertical = (point.y - item.frame.midY) / verticalRadius
        let threshold: CGFloat = 0.28

        var activeInputs = Set<String>()
        for directionalInput in directionalInputs {
            switch directionalInput.direction {
            case .up where vertical <= -threshold:
                activeInputs.insert(directionalInput.input)
            case .down where vertical >= threshold:
                activeInputs.insert(directionalInput.input)
            case .left where horizontal <= -threshold:
                activeInputs.insert(directionalInput.input)
            case .right where horizontal >= threshold:
                activeInputs.insert(directionalInput.input)
            default:
                break
            }
        }
        return activeInputs
    }

    private func playTouchHaptic() {
        hapticFeedbackPerformer.play()
    }

    private func updateThumbstick(item: ManicSkinResolvedItem, element: String, point: CGPoint) {
        let center = CGPoint(x: item.frame.midX, y: item.frame.midY)
        let radius = max(min(item.frame.width, item.frame.height) * 0.5, 1)
        var x = (point.x - center.x) / radius
        var y = -(point.y - center.y) / radius
        let length = sqrt(x * x + y * y)
        if length > 1 {
            x /= length
            y /= length
        }
        if abs(x) < 0.1 {
            x = 0
        }
        if abs(y) < 0.1 {
            y = 0
        }

        let position = CGPoint(x: x, y: y)
        NativeMetalDiagnostics.log(
            "SKIN_THUMBSTICK_UPDATE",
            "item=\(item.id) element=\(element) point=\(NativeMetalDiagnostics.point(point)) position=\(NativeMetalDiagnostics.point(position))"
        )
        controllerBridge.setThumbstick(element: element, position: position)
        setThumbstickVisual(item, position: position, radius: radius)
    }

    private func item(at point: CGPoint) -> ManicSkinResolvedItem? {
        resolvedRepresentation?.items
            .filter { effectiveHitFrame(for: $0).contains(point) }
            .min { lhs, rhs in
                let lhsFrame = effectiveHitFrame(for: lhs)
                let rhsFrame = effectiveHitFrame(for: rhs)
                return lhsFrame.width * lhsFrame.height < rhsFrame.width * rhsFrame.height
            }
    }

    private func isInputStillActive(_ input: String) -> Bool {
        activeTouches.values.contains { activeTouch in
            switch activeTouch.item.kind {
            case .buttons(let inputs):
                return inputs.contains(input)
            case .directionalPad:
                return activeTouch.directionalInputs.contains(input)
            case .thumbstick:
                return false
            }
        }
    }

    private func isThumbstickElementStillActive(_ element: String) -> Bool {
        activeTouches.values.contains { activeTouch in
            guard case .thumbstick(let activeElement) = activeTouch.item.kind else {
                return false
            }
            return activeElement == element
        }
    }

    private func isItemStillActive(_ itemID: Int) -> Bool {
        activeTouches.values.contains { $0.item.id == itemID }
    }

    private func effectiveHitFrame(for item: ManicSkinResolvedItem) -> CGRect {
        switch item.kind {
        case .buttons, .directionalPad:
            return item.hitFrame
        case .thumbstick:
            return item.frame
        }
    }

    private func describeItem(_ item: ManicSkinResolvedItem) -> String {
        let kind: String
        switch item.kind {
        case .buttons(let inputs):
            kind = "buttons:\(inputs.joined(separator: ","))"
        case .directionalPad(let directionalInputs):
            let inputs = directionalInputs.map { "\($0.direction.rawValue)=\($0.input)" }.joined(separator: ",")
            kind = "dpad:\(inputs)"
        case .thumbstick(let element):
            kind = "thumbstick:\(element)"
        }
        return "id=\(item.id) kind=\(kind) frame=\(NativeMetalDiagnostics.rect(item.frame)) visual=\(NativeMetalDiagnostics.rect(item.visualFrame)) hit=\(NativeMetalDiagnostics.rect(item.hitFrame))"
    }

    private func setItemPressed(_ itemID: Int, pressed: Bool) {
        guard let imageView = itemImageViews[itemID] else {
            return
        }

        sendPressedLook(itemID, pressed: pressed)
        UIView.animate(withDuration: 0.08) {
            imageView.alpha = pressed ? 0.58 : 0.94
            imageView.transform = pressed ? CGAffineTransform(scaleX: 0.94, y: 0.94) : .identity
        }
    }

    private func setThumbstickVisual(_ item: ManicSkinResolvedItem, position: CGPoint, radius: CGFloat) {
        guard let imageView = itemImageViews[item.id] else {
            return
        }

        let travel = thumbstickVisualTravel(for: item, radius: radius)
        sendItemState(item.id, alpha: 0.74, scale: 1,
                      translation: CGPoint(x: position.x * travel, y: -position.y * travel))
        imageView.alpha = 0.74
        imageView.transform = CGAffineTransform(
            translationX: position.x * travel,
            y: -position.y * travel
        )
    }

    private func thumbstickVisualTravel(for item: ManicSkinResolvedItem, radius: CGFloat) -> CGFloat {
        let controlDiameter = min(item.frame.width, item.frame.height)
        let visualDiameter = min(item.visualFrame.width, item.visualFrame.height)
        let legacyTravel = radius * 0.22
        guard controlDiameter > 1, visualDiameter > 1 else {
            return legacyTravel
        }

        let visualRatio = visualDiameter / controlDiameter
        guard visualRatio < 0.75 else {
            return legacyTravel
        }

        let containedTravel = max((controlDiameter - visualDiameter) * 0.5, 0)
        return max(containedTravel, legacyTravel)
    }

    private func resetThumbstickVisual(_ itemID: Int) {
        guard let imageView = itemImageViews[itemID] else {
            return
        }

        sendItemState(itemID, alpha: 0.94, scale: 1)
        UIView.animate(withDuration: 0.12) {
            imageView.alpha = 0.94
            imageView.transform = .identity
        }
    }

    private func notifyViewportChanged() {
        onGameViewportFrameChanged?(activeGameViewportFrame)
    }
}

private struct ActiveTouch {
    let item: ManicSkinResolvedItem
    var directionalInputs = Set<String>()
    weak var uiTouch: UITouch?
    var fromUIKit = false

    var isStale: Bool {
        guard fromUIKit else {
            return false
        }
        guard let uiTouch else {
            return true
        }
        guard uiTouch.phase == .ended || uiTouch.phase == .cancelled else {
            return false
        }
        // The view may be about to be told: leave it the time to act on it.
        return ProcessInfo.processInfo.systemUptime - uiTouch.timestamp > 0.05
    }

    var thumbstickElement: String? {
        if case .thumbstick(let element) = item.kind {
            return element
        }
        return nil
    }
}

struct ManicSkinFallbackTarget {
    let itemID: Int
    let isThumbstick: Bool
    let description: String
}

private enum TouchTrackingKey: Hashable {
    case ui(ObjectIdentifier)
    case bridged(Int64)
}

final class TouchHapticFeedbackPerformer {
    static let shared = TouchHapticFeedbackPerformer()

    private var hapticEngine: CHHapticEngine?
    private var impactGenerator: UIImpactFeedbackGenerator?
    private var impactGeneratorLevel: TouchHapticFeedbackLevel = .off
    private let supportsCoreHaptics = CHHapticEngine.capabilitiesForHardware().supportsHaptics

    private init() {}

    func play() {
        play(level: .current)
    }

    func play(level: TouchHapticFeedbackLevel) {
        guard level != .off else {
            impactGenerator = nil
            impactGeneratorLevel = .off
            return
        }

        if supportsCoreHaptics {
            do {
                try playCoreHaptic(level: level)
                return
            } catch {
                NSLog("DukeX touch haptic Core Haptics fallback: %@", error.localizedDescription)
            }
        }

        playUIKitImpact(level: level)
    }

    private func playCoreHaptic(level: TouchHapticFeedbackLevel) throws {
        let engine = try coreHapticEngine()
        let event = CHHapticEvent(
            eventType: .hapticTransient,
            parameters: [
                CHHapticEventParameter(parameterID: .hapticIntensity, value: level.hapticIntensity),
                CHHapticEventParameter(parameterID: .hapticSharpness, value: level.hapticSharpness)
            ],
            relativeTime: 0
        )
        let pattern = try CHHapticPattern(events: [event], parameters: [])
        let player = try engine.makePlayer(with: pattern)
        try player.start(atTime: CHHapticTimeImmediate)
    }

    private func coreHapticEngine() throws -> CHHapticEngine {
        if let hapticEngine {
            return hapticEngine
        }

        let engine = try CHHapticEngine()
        engine.stoppedHandler = { [weak self] _ in
            self?.hapticEngine = nil
        }
        engine.resetHandler = { [weak self] in
            do {
                try self?.hapticEngine?.start()
            } catch {
                self?.hapticEngine = nil
            }
        }
        try engine.start()
        hapticEngine = engine
        return engine
    }

    private func playUIKitImpact(level: TouchHapticFeedbackLevel) {
        if impactGenerator == nil || impactGeneratorLevel != level {
            impactGenerator = UIImpactFeedbackGenerator(style: level.feedbackStyle)
            impactGeneratorLevel = level
            impactGenerator?.prepare()
        }

        impactGenerator?.impactOccurred()
        impactGenerator?.prepare()
    }
}

private extension TouchHapticFeedbackLevel {
    var feedbackStyle: UIImpactFeedbackGenerator.FeedbackStyle {
        switch self {
        case .off, .low:
            return .light
        case .medium:
            return .medium
        case .high:
            return .heavy
        }
    }

    var hapticIntensity: Float {
        switch self {
        case .off:
            return 0
        case .low:
            return 0.35
        case .medium:
            return 0.7
        case .high:
            return 1
        }
    }

    var hapticSharpness: Float {
        switch self {
        case .off:
            return 0
        case .low:
            return 0.35
        case .medium:
            return 0.65
        case .high:
            return 0.95
        }
    }
}

/// Hands the on-screen controls artwork to the Metal renderer, which draws
/// it into the game frame. With the artwork drawn by iOS on top of the game
/// layer, only ~45 frames a second reached the screen; drawn by us, ~60
/// (log 804fd43e). The core may not be loaded yet when the skin is built,
/// so everything sent is kept and sent again once it is.
final class ManicSkinGameImageBridge {
    static let shared = ManicSkinGameImageBridge()

    private typealias SetEnabled = @convention(c) (CInt) -> Void
    private typealias Clear = @convention(c) () -> Void
    private typealias SetImage = @convention(c) (
        CInt, UnsafeRawPointer, CInt, CInt, CInt, Float, Float, Float, Float
    ) -> Void
    private typealias SetState = @convention(c) (CInt, Float, Float, Float, Float) -> Void

    private var setEnabledFn: SetEnabled?
    private var clearFn: Clear?
    private var setImageFn: SetImage?
    private var setStateFn: SetState?

    private struct Layer {
        var pixels: Data
        var width: Int
        var height: Int
        var stride: Int
        var frame: CGRect // fractions of the screen
        var alpha: Float = 1
        var scale: Float = 1
        var tx: Float = 0
        var ty: Float = 0
    }

    private var layers: [Int32: Layer] = [:]
    private var enabled = false
    private var visible = true // false while a physical controller is used
    private var retryScheduled = false

    /// Whether the controls are drawn by the renderer instead of UIKit.
    static var isActive: Bool {
        let defaults = UserDefaults.standard
        let fullScreen = defaults.object(
            forKey: EmulatorFileStore.displayFullScreenLayerEnabledKey
        ) as? Bool ?? true
        let inGame = defaults.object(
            forKey: EmulatorFileStore.touchSkinInGameImageEnabledKey
        ) as? Bool ?? true
        return fullScreen && inGame
    }

    func reset() {
        layers.removeAll()
        enabled = false
        if resolveIfNeeded() {
            clearFn?()
            setEnabledFn?(0)
        }
    }

    /// Hides or shows the artwork without discarding it.
    func setVisible(_ visible: Bool) {
        self.visible = visible
        if resolveIfNeeded() {
            setEnabledFn?(enabled && visible ? 1 : 0)
        }
    }

    /// Starts a new set of artwork (after a skin layout).
    func begin() {
        layers.removeAll()
        enabled = true
        if resolveIfNeeded() {
            clearFn?()
            setEnabledFn?(visible ? 1 : 0)
        } else {
            scheduleRetry()
        }
    }

    func setImage(id: Int32, image: UIImage, frame: CGRect, in bounds: CGRect, alpha: Float) {
        guard bounds.width > 1, bounds.height > 1,
              let layer = Self.makeLayer(image: image, frame: frame, bounds: bounds) else {
            return
        }
        var stored = layer
        stored.alpha = alpha
        layers[id] = stored
        if resolveIfNeeded() {
            push(id: id, layer: stored)
        } else {
            scheduleRetry()
        }
    }

    func setState(id: Int32, alpha: Float, scale: Float, translation: CGPoint, in bounds: CGRect) {
        guard var layer = layers[id], bounds.width > 1, bounds.height > 1 else {
            return
        }
        layer.alpha = alpha
        layer.scale = scale
        layer.tx = Float(translation.x / bounds.width)
        layer.ty = Float(translation.y / bounds.height)
        layers[id] = layer
        if resolveIfNeeded() {
            setStateFn?(id, layer.alpha, layer.scale, layer.tx, layer.ty)
        }
    }

    private func push(id: Int32, layer: Layer) {
        layer.pixels.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else {
                return
            }
            setImageFn?(id, base, CInt(layer.width), CInt(layer.height), CInt(layer.stride),
                        Float(layer.frame.minX), Float(layer.frame.minY),
                        Float(layer.frame.width), Float(layer.frame.height))
        }
        setStateFn?(id, layer.alpha, layer.scale, layer.tx, layer.ty)
    }

    private func pushAll() {
        clearFn?()
        for (id, layer) in layers {
            push(id: id, layer: layer)
        }
        setEnabledFn?(enabled && visible ? 1 : 0)
    }

    private func scheduleRetry() {
        guard !retryScheduled else {
            return
        }
        retryScheduled = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak self] in
            guard let self else {
                return
            }
            self.retryScheduled = false
            guard self.enabled else {
                return
            }
            if self.resolveIfNeeded() {
                self.pushAll()
            } else {
                self.scheduleRetry()
            }
        }
    }

    @discardableResult
    private func resolveIfNeeded() -> Bool {
        if setImageFn != nil {
            return true
        }
        guard let frameworksURL = Bundle.main.privateFrameworksURL else {
            return false
        }
        // Only a core that is already loaded: never load it from here.
        let coreURL = frameworksURL.appendingPathComponent("libxemu-ios-core.dylib")
        guard let handle = dlopen(coreURL.path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD),
              let enabledSymbol = dlsym(handle, "xemu_ios_skin_set_enabled"),
              let clearSymbol = dlsym(handle, "xemu_ios_skin_clear"),
              let imageSymbol = dlsym(handle, "xemu_ios_skin_set_image"),
              let stateSymbol = dlsym(handle, "xemu_ios_skin_set_state") else {
            return false
        }
        setEnabledFn = unsafeBitCast(enabledSymbol, to: SetEnabled.self)
        clearFn = unsafeBitCast(clearSymbol, to: Clear.self)
        setImageFn = unsafeBitCast(imageSymbol, to: SetImage.self)
        setStateFn = unsafeBitCast(stateSymbol, to: SetState.self)
        return true
    }

    /// Premultiplied BGRA pixels of the image at its own pixel size.
    private static func makeLayer(image: UIImage, frame: CGRect, bounds: CGRect) -> Layer? {
        let pixelWidth = max(1, Int((image.size.width * image.scale).rounded()))
        let pixelHeight = max(1, Int((image.size.height * image.scale).rounded()))
        guard pixelWidth <= 8192, pixelHeight <= 8192 else {
            return nil
        }
        let stride = pixelWidth * 4
        var data = Data(count: stride * pixelHeight)
        let drawn: Bool = data.withUnsafeMutableBytes { raw in
            guard let base = raw.baseAddress,
                  let context = CGContext(
                      data: base,
                      width: pixelWidth,
                      height: pixelHeight,
                      bitsPerComponent: 8,
                      bytesPerRow: stride,
                      space: CGColorSpaceCreateDeviceRGB(),
                      bitmapInfo: CGImageAlphaInfo.premultipliedFirst.rawValue |
                          CGBitmapInfo.byteOrder32Little.rawValue
                  ) else {
                return false
            }
            // UIKit draws top-down: flip so row 0 is the top of the image
            context.translateBy(x: 0, y: CGFloat(pixelHeight))
            context.scaleBy(x: 1, y: -1)
            UIGraphicsPushContext(context)
            image.draw(in: CGRect(x: 0, y: 0, width: pixelWidth, height: pixelHeight))
            UIGraphicsPopContext()
            return true
        }
        guard drawn else {
            return nil
        }
        let fraction = CGRect(
            x: frame.minX / bounds.width,
            y: frame.minY / bounds.height,
            width: frame.width / bounds.width,
            height: frame.height / bounds.height
        )
        return Layer(pixels: data, width: pixelWidth, height: pixelHeight,
                     stride: stride, frame: fraction)
    }
}
