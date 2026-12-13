import Foundation

/// Must match DukeXDisplayStats in pgraph/mtl/renderer.c
struct DukeXDisplayStats {
    var sampleID: UInt64 = 0
    var presenterFPS: Double = 0
    var guestFPS: Double = 0
    var frameMS: Double = 0
    var gpuBusy: Double = 0
    var vertexMiBPerSecond: Double = 0
    var drawsPerFrame: Int32 = 0
    var surfaceDownloadsPerSecond: Int32 = 0
    var surfaceUploadsPerSecond: Int32 = 0
    var surfaceTexturesPerSecond: Int32 = 0
    var textureUploadsPerSecond: Int32 = 0
    var skippedDrawsPerSecond: Int32 = 0
    var pipelines: Int32 = 0
    var shaders: Int32 = 0
}

struct AppResourceStats {
    let cpuPercent: Double
    let residentMemoryBytes: UInt64
    let thermalState: ProcessInfo.ThermalState
}
