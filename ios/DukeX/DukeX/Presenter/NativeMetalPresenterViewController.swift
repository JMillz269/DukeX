import UIKit

final class NativeMetalPresenterViewController: UIViewController {
    var onGeometryChanged: ((String) -> Void)?

    override var prefersStatusBarHidden: Bool {
        true
    }

    /*
     * iOS holds back touches at the edges of the screen until it knows that they
     * are none of its own swipes, and the triggers are right there. With this
     * the first swipe is the app's and only a second one is the system's.
     */
    var touchControlsShown = false {
        didSet {
            guard touchControlsShown != oldValue else {
                return
            }
            setNeedsUpdateOfScreenEdgesDeferringSystemGestures()
            setNeedsUpdateOfHomeIndicatorAutoHidden()
        }
    }

    override var preferredScreenEdgesDeferringSystemGestures: UIRectEdge {
        touchControlsShown ? .all : []
    }

    /* iOS does not defer its gestures while the home indicator hides itself */
    override var prefersHomeIndicatorAutoHidden: Bool {
        !touchControlsShown
    }

    override var supportedInterfaceOrientations: UIInterfaceOrientationMask {
        .all
    }

    override func viewDidLayoutSubviews() {
        super.viewDidLayoutSubviews()
        NativeMetalDiagnostics.log(
            "VC_LAYOUT",
            "bounds=\(NativeMetalDiagnostics.rect(view.bounds)) safe=\(NativeMetalDiagnostics.insets(view.safeAreaInsets))"
        )
        onGeometryChanged?("layout")
    }

    override func viewSafeAreaInsetsDidChange() {
        super.viewSafeAreaInsetsDidChange()
        NativeMetalDiagnostics.log(
            "VC_SAFE_AREA",
            "bounds=\(NativeMetalDiagnostics.rect(view.bounds)) safe=\(NativeMetalDiagnostics.insets(view.safeAreaInsets))"
        )
        onGeometryChanged?("safe-area")
    }

    override func viewWillTransition(to size: CGSize, with coordinator: UIViewControllerTransitionCoordinator) {
        super.viewWillTransition(to: size, with: coordinator)

        NativeMetalDiagnostics.log(
            "VC_TRANSITION_START",
            "target=\(NativeMetalDiagnostics.rect(CGRect(origin: .zero, size: size))) current=\(NativeMetalDiagnostics.rect(view.bounds)) coordinatorAnimated=\(coordinator.isAnimated ? 1 : 0)"
        )
        onGeometryChanged?("transition-start")
        NSLog("DukeX rotation: started, to %.0fx%.0f", size.width, size.height)
        coordinator.animate(alongsideTransition: nil) { [weak self] _ in
            NSLog("DukeX rotation: finished")
            if let self {
                NativeMetalDiagnostics.log(
                    "VC_TRANSITION_END",
                    "bounds=\(NativeMetalDiagnostics.rect(self.view.bounds)) safe=\(NativeMetalDiagnostics.insets(self.view.safeAreaInsets))"
                )
            }
            self?.onGeometryChanged?("transition-end")
        }
    }
}
