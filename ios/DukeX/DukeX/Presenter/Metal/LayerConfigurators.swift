import Foundation
import QuartzCore

enum MetalHUDLayerConfigurator {
    static func apply(to layer: CAMetalLayer) {
        guard MetalDiagnostics.performanceHUDRequested else {
            layer.developerHUDProperties = [
                "mode": "disabled",
                "logging": "disabled",
            ]
            return
        }

        layer.developerHUDProperties = [
            "mode": "main",
            "logging": "default",
            "positionX": 12,
            "positionY": 12,
            "MTL_HUD_ENABLED": 1,
            "MTL_HUD_LOG_ENABLED": 1,
            "MTL_HUD_LOG_SHADER_ENABLED": 1,
            "MTL_HUD_ENCODER_TIMING_ENABLED": 1,
            "MTL_HUD_SHOW_ZERO_METRICS": 1,
            "MTL_HUD_OPACITY": 1.0,
        ]
        NSLog("Metal HUD developer properties applied to CAMetalLayer")
    }
}
