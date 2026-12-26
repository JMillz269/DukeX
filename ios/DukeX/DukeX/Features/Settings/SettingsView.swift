import SwiftUI

struct SettingsView: View {
    @ObservedObject var store: EmulatorFileStore
    @ObservedObject var profileStore: InsigniaProfileStore
    let runtimeState: EmulatorCoreRuntime.RunState
    let autoJITStatus: String?
    let importSystemFiles: () -> Void
    let importSkins: () -> Void
    @State private var lilyDedicationTapCount = 0
    @State private var lastLilyDedicationTapDate: Date?
    @State private var lilyDedicationJiggleAngle = 0.0
    @State private var lilyDedicationJiggleOffset: CGFloat = 0
    @State private var isCloudSaveOperationRunning = false

    @ViewBuilder
    private var frameLockSettings: some View {
        Toggle(isOn: $store.frameLockEnabled) {
            Label("GPU: Steady Frame Timing", systemImage: "metronome")
        }
        .disabled(!store.metalFrameAheadEnabled)

        Text("On (default): each frame goes to the screen as soon as the game shows it, and the game's 60 Hz refresh is kept in step with the screen's, so fewer frames appear one refresh late or early. Needs CPU Runs One Frame Ahead. Turn it off if motion looks less even than before. Changes apply on the next launch.")
            .font(.footnote)
            .foregroundStyle(.secondary)
    }

    /// Apart from the section they are in, which is long enough for the compiler
    @ViewBuilder
    private var directTranslationSettings: some View {
        Toggle(isOn: $store.directTranslationEnabled) {
            Label("CPU: Direct Translation", systemImage: "bolt")
        }
        .disabled(!store.directPageMapEnabled)

        Text("On (default): most of the game's code, including floating point, is translated straight into ARM code, which is less than half as long as the usual translation. SSE code still goes the usual way. Needs Direct Page Map. Turn it off if a game crashes, freezes or behaves oddly. Changes apply on the next launch.")
            .font(.footnote)
            .foregroundStyle(.secondary)

        Toggle(isOn: $store.directTranslationCompareEnabled) {
            Label("CPU: Compare Direct Translation (Test)", systemImage: "arrow.left.arrow.right")
        }
        .disabled(!store.directPageMapEnabled || store.pageMapCompareEnabled || store.lightBarriersCompareEnabled)

        Text("On: switches direct translation on and off every 10 seconds and writes the result to the log, whatever the setting above says. Expect a short hitch at each switch. Stand still in a slow spot for a few minutes, then turn this off again. Changes apply on the next launch.")
            .font(.footnote)
            .foregroundStyle(.secondary)
    }

    var body: some View {
        List {
            Section("Runtime") {
                Toggle(isOn: $store.universalJITEnabled) {
                    Label("Universal.js JIT", systemImage: "bolt.horizontal.circle")
                }

                Text("Required on iOS 26 or later. iOS 16 through 18 use W^X reprotection after JIT is enabled.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.autoJITBeforeLaunchEnabled) {
                    Label("Auto-enable via StikDebug", systemImage: "arrow.triangle.2.circlepath")
                }

                Text("Automatically enables the active JIT path before launching a game.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.autoLaunchDashboardOnOpenEnabled) {
                    Label("Auto Launch Dashboard", systemImage: "rectangle.grid.1x2.fill")
                }

                Text("Recommended only if you use XBMC or another replacement dashboard.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                CoreStatusRow(state: runtimeState)
                AutoJITStatusRow(status: autoJITStatus)
            }
            .dukeXThemedListRowBackground()

            Section("Display") {
                Picker(selection: $store.displayAspectMode) {
                    ForEach(DisplayAspectMode.allCases) { mode in
                        Text(mode.title).tag(mode)
                    }
                } label: {
                    Label("Aspect Ratio", systemImage: "aspectratio")
                }
                .pickerStyle(.segmented)

                Text("Aspect Ratio: \(store.displayAspectMode.detail)")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Picker(selection: $store.displayFitMode) {
                    ForEach(DisplayFitMode.allCases) { mode in
                        Text(mode.title).tag(mode)
                    }
                } label: {
                    Label("Fit", systemImage: "arrow.up.left.and.arrow.down.right")
                }
                .pickerStyle(.segmented)

                Text("Fit: \(store.displayFitMode.detail) Both apply right away, also from the in-game menu.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Picker(selection: $store.resolutionScale) {
                    ForEach(ResolutionScale.allCases) { scale in
                        Text(scale.title).tag(scale)
                    }
                } label: {
                    Label("Resolution", systemImage: "square.resize.up")
                }
                .pickerStyle(.segmented)

                Text("Resolution: draws 3D at 1x (default), 1.5x, 2x or 3x the game's own size. Higher looks sharper and uses much more GPU, which means more heat and possibly lower frame rates. Applies to the next game you launch after restarting the app.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Picker(selection: $store.presentScaleCap) {
                    ForEach(PresentScaleCap.allCases) { cap in
                        Text(cap.title).tag(cap)
                    }
                } label: {
                    Label("Display Sharpness", systemImage: "scope")
                }
                .pickerStyle(.segmented)

                Text("Native (default): the final picture uses every pixel of the screen. 2x, 1.5x or 1x: it uses fewer pixels per point and iOS stretches it, which saves GPU work and heat. The game itself is drawn the same; only the last step and the touch controls get a little softer. Fully close and reopen DukeX after changing it.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalFXAAEnabled) {
                    Label("Anti-aliasing (FXAA)", systemImage: "wand.and.stars")
                }

                Text("Off by default. Smooths jagged edges on the finished picture for little GPU work, but softens in-game text and HUD slightly. Touch controls stay sharp. Applies to the next game you launch after restarting the app.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Picker(selection: $store.consoleVideoMode) {
                    ForEach(ConsoleVideoMode.allCases) { mode in
                        Text(mode.title).tag(mode)
                    }
                } label: {
                    Label("Xbox TV Mode", systemImage: "tv")
                }

                Text("\(store.consoleVideoMode.detail) Games read this when they start, so a change shows after Restart Game or the next game you launch. Only games with widescreen support change.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.touchSkinInGameImageEnabled) {
                    Label("Touch Controls: Draw in Game Image", systemImage: "square.on.square")
                }

                Text("On (default, Metal renderer with Full-Screen Game Layer): the on-screen controls are drawn into the game's own image instead of on top of it. iOS then has nothing to combine over the game, which kept the screen at about 45 FPS. Off: drawn by iOS on top. Applies the next time the controls are laid out.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.displayFullScreenLayerEnabled) {
                    Label("Full-Screen Game Layer", systemImage: "rectangle.inset.filled")
                }

                Text("On: with on-screen controls, the game layer still covers the whole screen and the game is drawn into the controls' screen area. This lets iOS show frames sooner. Off: the layer is shrunk to that area (the old behavior). Applies the next time the screen layout changes, such as on rotation.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalHUDEnabled) {
                    Label("Metal HUD", systemImage: "gauge.with.dots.needle.67percent")
                }

                Text("Off by default. Changes apply the next time the emulator view starts.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.forceThirtyFPSLockEnabled) {
                    Label("Lock Gameplay to 30 FPS", systemImage: "30.circle")
                }

                Text("Forces 30 FPS FIFO pacing while the emulator is running. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.depthClampEnabled) {
                    Label("Depth Clamp", systemImage: "square.stack.3d.down.forward")
                }

                Text("Clamps guest shader depth on iOS instead of discarding fragments outside the guest clip range. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalFrameAheadEnabled) {
                    Label("Metal: CPU Runs One Frame Ahead (Test)", systemImage: "forward.frame")
                }

                Text("Off: the CPU waits for the GPU to finish each frame. On: it starts the next frame without waiting. May be faster, or may cause uneven frame pacing, input delay or graphical glitches. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                frameLockSettings

                Toggle(isOn: $store.metalKeepDepthEnabled) {
                    Label("Metal: Keep Depth Between Draws", systemImage: "square.stack.3d.down.right")
                }

                Toggle(isOn: $store.metalDeferSubmitEnabled) {
                    Label("Metal: Submit at Pass Breaks", systemImage: "tray.and.arrow.up")
                }

                Toggle(isOn: $store.metalRelaxedMathEnabled) {
                    Label("Metal: Relaxed Shader Math", systemImage: "function")
                }

                Text("On: game shaders are compiled with Metal's relaxed math (faster arithmetic; infinities and NaNs still behave). Off: strict IEEE math, as before. If colors, lighting or fog look different, turn this off. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalFoldClearsEnabled) {
                    Label("Metal: Clear in Next Pass", systemImage: "eraser")
                }

                Text("Keep Depth (on): draws without depth testing stay in the current render pass instead of splitting it. Clear in Next Pass (on): a full depth clear happens at the start of the next render pass instead of in a pass of its own. Submit at Pass Breaks (off by default): sends draws to the GPU only when a render pass ends; fewer passes, but it ran hotter in Hunter. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalLatePresentEnabled) {
                    Label("Metal: Present After the Frame", systemImage: "square.stack.3d.forward.dottedline")
                }

                Text("On (default): the screen image is only taken from iOS once the frame has finished on the GPU, and drawn from another thread. Each one is then held for much less time, which matters when iOS combines the game with the on-screen controls. Off: the old way. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalQueriesEnabled) {
                    Label("Metal: Occlusion Queries", systemImage: "eye")
                }

                Text("On: games learn how much of an object was visible, as on the console (used to hide things behind walls and for sun glare). Off: games are always told nothing was visible, as before. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalAsyncReportsEnabled) {
                    Label("Metal: Don't Wait for Visibility Results", systemImage: "eye.circle")
                }

                Text("On (default): with CPU Runs One Frame Ahead also on, occlusion query results reach the game when the GPU has them, without stopping the CPU to wait. Results can arrive a little later; turn off if sun glare or objects flicker or disappear. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalReuseReportsEnabled) {
                    Label("Metal: Reuse Visibility Result When Stuck", systemImage: "eye.trianglebadge.exclamationmark")
                }
                .disabled(!store.metalAsyncReportsEnabled)

                Text("On (default): when a game stops to wait for one or two visibility results a frame (Morrowind, probably for sun glare), it gets the last frame's result instead of waiting for the GPU. Needs Don't Wait for Visibility Results. Turn it off if sun glare looks wrong. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.metalDirectShadersEnabled) {
                    Label("Metal: Direct Shaders (experimental)", systemImage: "bolt")
                }

                Text("Off (default): shaders are translated to Metal through SPIR-V. On: vertex and pixel shaders are written as Metal code directly, skipping the translation step when a shader is first built. A shader that fails to build this way uses the old path and is noted in the log. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.depthWritebackEnabled) {
                    Label("Metal: Depth Buffer Write-back", systemImage: "square.3.layers.3d.down.right")
                }

                Text("On: depth buffers are copied to the console's memory when a game reads them there (some fog, shadow and post effects, and depth formats the GPU cannot read directly). Off: depth stays on the GPU only, as before. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Picker(selection: $store.metalRendererMode) {
                    ForEach(MetalRendererMode.allCases) { mode in
                        Text(mode.title).tag(mode)
                    }
                } label: {
                    Label("Metal: Renderer", systemImage: "cpu")
                }
                .pickerStyle(.segmented)

                Text("Automatic (default): Metal 4 on devices that support it, otherwise Classic. Classic: always the older Metal renderer; try it if a game draws something wrong. Metal 4: ask for Metal 4 by hand; if it cannot start, Classic is used. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Picker(selection: $store.metal4PresentPath) {
                    ForEach(Metal4PresentPath.allCases) { path in
                        Text(path.title).tag(path)
                    }
                } label: {
                    Label("Metal 4: Present Path", systemImage: "rectangle.on.rectangle")
                }
                .pickerStyle(.segmented)

                Text("Only used by the Metal 4 renderer. Plain (default): finished frames go to the screen through a plain Metal command queue, as Classic does; all drawing stays on Metal 4. Metal 4 (test): frames go to the screen through a Metal 4 queue, which so far showed fewer frames when the GPU is busy. Metal 4 Wait (test): the same, but each frame is handed to iOS only after the GPU has finished it. All three log their timing. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.asyncShadersEnabled) {
                    Label("Metal: Build New Shaders in Background", systemImage: "hammer")
                }

                Text("On: the first time something new is drawn, its shader is built on a separate thread, so the game and its audio keep running; the object may be missing for a frame or two. Off: the game pauses until the shader is built. Shaders built once are saved, so later visits are smooth either way. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.asyncCachedShadersEnabled) {
                    Label("Metal: Build Saved Shaders in Background", systemImage: "hammer.circle")
                }

                Text("On: saved shaders are also built on the background threads; the game waits up to 4 ms for each, then skips the object until it is ready. Usually they take well under that, but after an iOS update iOS has to rebuild them all, which stalled the game for seconds at a time. Off: the game always waits, as before. Needs Build New Shaders in Background. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.rescaleLayoutsEnabled) {
                    Label("Metal: Quick Layout Changes", systemImage: "arrow.left.arrow.right.square")
                }

                Text("On: when a game clears a small effect image and switches its memory layout (Halo does this several times a frame), the switch happens on the GPU without copying the image through the console's memory. Only makes a difference with Resolution above 1x. Off: the old copies. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.skinRepeatEnabled) {
                    Label("Touch Controls: Quick Redraw", systemImage: "hand.tap")
                }

                Text("On: when only the touch controls changed, they are redrawn over the picture already on screen, without interrupting the frame being drawn. Off: the picture is copied again each time, as before. Needs Present After the Frame. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.audioAllCoresEnabled) {
                    Label("Audio: Use All CPU Cores (Test)", systemImage: "waveform")
                }

                Text("Off: the audio thread computes all sounds itself, to save power. On: one audio worker thread per CPU core. Turn on if sound crackles or to compare heat. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.timerBusyWaitEnabled) {
                    Label("Timers: Busy-Wait (Old Behavior)", systemImage: "timer")
                }

                Text("Off: the emulator's timer thread sleeps between timers, to save power. On: it spins on a CPU core, as before. Turn on only to compare, or if games stutter or run slow with it off. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.audioDSPEnabled) {
                    Label("Audio: Real-time DSP", systemImage: "waveform.badge.plus")
                }

                Text("xemu's \"Real-time DSP processing\": emulates the Xbox audio chip's effects processor, which games use for reverb, echo and environment effects. Off (xemu's default): only the dry voice mix is played, so effect tails are missing. On: more accurate sound, but it costs noticeable CPU (more heat). Games with their own config file ignore this. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.audioDSPJITEnabled) {
                    Label("Audio: DSP JIT", systemImage: "bolt.badge.clock")
                }

                Text("Only matters with Real-time DSP on. On (default): the audio effects processor is translated to native code, which costs much less CPU. Off: the slower interpreter. Fully close and reopen DukeX after changing it.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.audioSampleClockEnabled) {
                    Label("Audio: Sample Clock Fix", systemImage: "waveform")
                }

                Text("On: the audio chip's sample counter counts real audio samples, as in current xemu. Fixes sound effects that stop early, like Hunter: The Reckoning's gunshots. Off: the old counter, which ran far too fast. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.audioQuietVoiceLockEnabled) {
                    Label("Audio: Quiet Voice Lock", systemImage: "speaker.wave.2")
                }

                Text("On: when the game updates sound voices, the audio thread is not woken up each time (less CPU, as since December 10). Off: the old behavior, which wakes it every time. Turn off to compare if sounds cut off. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.audioFastRamEnabled) {
                    Label("Audio: Fast Memory Reads", systemImage: "memorychip")
                }

                Text("On: audio voices read guest memory directly, which uses less CPU. Off: the old, slower way. Turn off only to compare, or if audio sounds wrong. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Picker(selection: $store.efficiencyThreadsMode) {
                    ForEach(EfficiencyThreadsMode.allCases) { mode in
                        Text(mode.title).tag(mode)
                    }
                } label: {
                    Label("CPU: Efficiency Threads", systemImage: "leaf")
                }
                .pickerStyle(.segmented)

                Text("Off (default): as before. Shaders: shader building runs at utility priority, which lets iOS use the efficiency cores (less heat, but new shaders can take a little longer, so models may pop in for a moment in new areas). Audio: the sound thread runs at utility priority for as long as it keeps up, and at normal priority otherwise. Turn it off to compare if sound crackles. Both: shaders and audio. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.gameEfficiencyCoresEnabled) {
                    Label("CPU: Efficiency Cores for the Game (experimental)", systemImage: "leaf")
                }

                Text("Off (default): as before. On: in games that run steadily at 30 fps with time to spare, the emulated processor and graphics threads run at utility priority, which lets iOS use the efficiency cores. If a frame is not done halfway, they get normal priority until it is shown. After a late frame they stay at normal priority for a while. This should use less power, but can cause a late frame now and then. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.spinYieldEnabled) {
                    Label("CPU: Yield In Idle Loops", systemImage: "thermometer.medium")
                }

                Text("On: when the game's code is only waiting in a tight loop (for example, for a timer tick), the emulated CPU sleeps for a moment instead of spinning, which lowers heat. Off: the old behavior. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.spinQuickEnabled) {
                    Label("CPU: Sleep Sooner When Idle", systemImage: "moon.zzz")
                }
                .disabled(!store.spinYieldEnabled)

                Text("On (default): a loop that has proven to be only waiting is put to sleep after a few trips instead of a few hundred. Needs the setting above. Turn it off if a game stutters. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.hardFPUEnabled) {
                    Label("CPU: Hard FPU (JIT)", systemImage: "bolt")
                }

                Text("On: x87 math is compiled straight into the JIT as native floating-point instructions, like desktop xemu's Hard FPU option. Much faster in FPU-heavy games, but less exact: 80-bit precision becomes 64-bit and FPU exception flags are not tracked. Off: the exact software path (with Fast x87 Math). Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.hardSSEEnabled) {
                    Label("CPU: Hard SSE (JIT)", systemImage: "bolt.horizontal")
                }

                Text("On: SSE add, subtract, multiply, divide and square root (vector math used by many games for animation and physics) are compiled into the JIT as native instructions instead of helper calls. Less exact in rare cases: SSE exception flags are not tracked, flush-to-zero settings are ignored, and invalid results use a different NaN. Off: the exact path (with Fast SSE Math). Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.firstFitLocksEnabled) {
                    Label("CPU: Fast Locks", systemImage: "lock.open")
                }

                Text("On: the emulator's internal locks let a running thread take a lock straight back instead of always handing it to a sleeping thread (iOS's default), which cuts thousands of short sleeps a second. Off: iOS default. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.fastX87Enabled) {
                    Label("CPU: Fast x87 Math", systemImage: "function")
                }

                Text("On: the game's older-style floating-point math (Halo uses it heavily) runs on the phone's own FPU when the result is guaranteed to be identical, and only falls back to the slow software version for unusual values. Off: always use the software version. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.fastSSEEnabled) {
                    Label("CPU: Fast SSE Math", systemImage: "function")
                }

                Text("On: the game's newer-style (SSE) floating-point math runs on the phone's own FPU when the result is guaranteed to be identical, and only falls back to the slow software version for unusual values. Off: always use the software version. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.crossPageChainEnabled) {
                    Label("CPU: Chain Jumps Across Pages", systemImage: "link")
                }

                Text("On: translated code jumps straight to code in another 4 KB page instead of looking it up each time; the links are dropped whenever the game changes how that memory is mapped. Turn off if a game crashes or behaves oddly. Off: upstream behavior. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.jumpCacheHashEnabled) {
                    Label("CPU: Spread Jump Cache", systemImage: "square.grid.3x3")
                }

                Text("On: the cache that finds translated code after a return or indirect jump spreads entries over all its slots, so far fewer lookups miss. Off: upstream layout. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.inlineLookupEnabled) {
                    Label("CPU: Inline Jump Lookups", systemImage: "arrow.uturn.backward")
                }
                .disabled(!store.jumpCacheHashEnabled)

                Text("On: after a return or indirect jump, translated code checks that cache itself and only calls out to the emulator on a miss. Needs Spread Jump Cache. Off: every such jump calls out. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.directPageMapEnabled) {
                    Label("CPU: Direct Page Map", systemImage: "map")
                }

                Text("On: translated code finds the game's memory through a simple table of pages, which makes each read and write cheaper. Turn it off if a game crashes, freezes or shows glitches. Off: the usual lookup. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.pageMapCompareEnabled) {
                    Label("CPU: Compare Page Map (Test)", systemImage: "arrow.left.arrow.right")
                }

                Text("On: switches the direct page map on and off every 10 seconds and writes the result to the log, whatever the setting above says. Expect a short hitch at each switch. Stand still in a slow spot for a few minutes, then turn this off again. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.lightBarriersEnabled) {
                    Label("CPU: Lighter Memory Barriers", systemImage: "arrow.up.arrow.down")
                }

                Text("On (default): translated code no longer makes the processor wait before each read of the game's memory, and waits less before each write. The Xbox has only one processor, so most of that is not needed. Turn it off if a game crashes, or if the picture or sound glitches now and then. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.lightBarriersCompareEnabled) {
                    Label("CPU: Compare Memory Barriers (Test)", systemImage: "arrow.left.arrow.right")
                }
                .disabled(store.pageMapCompareEnabled)

                Text("On: switches the lighter barriers on and off every 10 seconds and writes the result to the log, whatever the setting above says. Expect a short hitch at each switch. Stand still in a slow spot for a few minutes, then turn this off again. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                directTranslationSettings

                Toggle(isOn: $store.gpuMipTargetsEnabled) {
                    Label("GPU: Mipmaps From Render Targets", systemImage: "square.stack.3d.down.right")
                }

                Text("On: when a game draws a texture's smaller sizes itself (Halo does this every frame), they are copied into the texture on the GPU instead of being read back to memory first, which avoids waiting for the GPU. Off: the old behavior. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.presentOnChangeEnabled) {
                    Label("GPU: Present Only New Frames", systemImage: "rectangle.on.rectangle")
                }

                Text("On: a frame is sent to the screen only when the game drew a new one (a 30 fps game no longer shows every frame twice), which saves GPU and display work. Off: every screen refresh is redrawn. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.presentUnlockedEnabled) {
                    Label("GPU: Unlock While Presenting", systemImage: "arrow.left.arrow.right")
                }

                Text("On: while a frame waits to be shown (and for the GPU), the emulated CPU can still read and write graphics registers instead of stalling. Off: the old behavior. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: $store.tcgProfileEnabled) {
                    Label("CPU: Profile Emulation (Test)", systemImage: "chart.bar")
                }

                Text("Samples where the emulated CPU thread spends its time and writes a summary to the log every 5 seconds. Uses a little CPU itself, so leave off when comparing heat. Changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
            .dukeXThemedListRowBackground()

            Section("Peripherals") {
                Toggle(isOn: $store.xboxHeadsetMicPeripheralEnabled) {
                    Label("Xbox Live Communicator", systemImage: "mic.circle")
                }

                Text("Experimental. Attaches an Xbox Live Communicator on launch and routes the iPhone microphone through it.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Toggle(isOn: .constant(false)) {
                    Label("Xbox Video Chat Camera", systemImage: "video.circle")
                }
                .disabled(true)

                Text("Experimental. Attaches an Xbox Video Chat camera on launch and routes the iPhone face camera through it.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
            .dukeXThemedListRowBackground()

            Section("Themes") {
                ThemeSettingsView(store: store)
            }
            .dukeXThemedListRowBackground()

            Section("Touch Controls") {
                VStack(alignment: .leading, spacing: 4) {
                    Label("Haptic Feedback", systemImage: "hand.tap")
                    Text("Default Medium. Adjusts haptic feedback intensity to preference.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }

                Picker(selection: $store.touchHapticFeedbackLevel) {
                    ForEach(TouchHapticFeedbackLevel.allCases) { level in
                        Text(level.title).tag(level)
                    }
                } label: {
                    Text("Haptic Feedback")
                }
                .pickerStyle(.segmented)
                .labelsHidden()
                .onChange(of: store.touchHapticFeedbackLevel) { level in
                    TouchHapticFeedbackPerformer.shared.play(level: level)
                }

                NavigationLink {
                    SkinAssignmentView(store: store)
                } label: {
                    SkinAssignmentSummaryRow(selectedSkinName: store.selectedSkinSummaryText,
                                             skinCount: store.skins.count)
                }

                Button(action: importSkins) {
                    Label("Import Skin", systemImage: "tray.and.arrow.down")
                }
            }
            .dukeXThemedListRowBackground()

            Section("Library") {
                LibraryColumnSettingsView(store: store)
            }
            .dukeXThemedListRowBackground()

            Section("Advanced") {
                Picker(selection: $store.tbCacheSize) {
                    ForEach(TBCacheSize.allCases) { size in
                        Text(size.title).tag(size)
                    }
                } label: {
                    Label("TB Cache Size", systemImage: "memorychip")
                }
                .pickerStyle(.segmented)

                Text("Controls the JIT translated block cache. 64 MB is the current default; changes apply on the next launch.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
            .dukeXThemedListRowBackground()

            Section("Network") {
                Toggle(isOn: $store.forceInsigniaNATEnabled) {
                    Label("Force NAT to Insignia", systemImage: "network")
                }

                Text("On by default. Uses Insignia DNS routing for Xbox Live services.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                Group {
                    LabeledContent("DNS Server") {
                        TextField(NetworkSettings.insigniaDNSServer, text: $store.natDNSServer)
                            .keyboardType(.numbersAndPunctuation)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                            .multilineTextAlignment(.trailing)
                    }

                    Picker(selection: $store.natPortProtocol) {
                        Text("UDP").tag("udp")
                        Text("TCP").tag("tcp")
                    } label: {
                        Label("Forward Protocol", systemImage: "arrow.left.arrow.right")
                    }
                    .pickerStyle(.segmented)

                    LabeledContent("Host Port") {
                        TextField(NetworkSettings.defaultHostPort, text: $store.natHostPort)
                            .keyboardType(.numberPad)
                            .multilineTextAlignment(.trailing)
                            .frame(maxWidth: 96)
                    }

                    LabeledContent("Guest Port") {
                        TextField(NetworkSettings.defaultGuestPort, text: $store.natGuestPort)
                            .keyboardType(.numberPad)
                            .multilineTextAlignment(.trailing)
                            .frame(maxWidth: 96)
                    }
                }
                .disabled(store.forceInsigniaNATEnabled)
                .opacity(store.forceInsigniaNATEnabled ? 0.45 : 1)

                Group {
                    Toggle(isOn: $store.cloudSaveSyncEnabled) {
                        Label("Cloud Sync Saves", systemImage: "icloud")
                    }

                    Text("Experimental. Off by default. Uses xb.live services to sync your save files automatically across your physical Xbox hardware, DukeX, and other compatible emulators.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)

                    Button(action: pushSavesToCloud) {
                        CloudSaveActionLabel(
                            title: "Push Saves to Cloud",
                            detail: "Manually uploads the latest saves from the Xbox HDD to xb.live.",
                            systemImage: "icloud.and.arrow.up"
                        )
                    }
                    .buttonStyle(.plain)

                    Button(action: pullSavesFromCloud) {
                        CloudSaveActionLabel(
                            title: "Pull Saves from Cloud",
                            detail: "Manually downloads cloud saves and imports missing titles into the Xbox HDD.",
                            systemImage: "icloud.and.arrow.down"
                        )
                    }
                    .buttonStyle(.plain)

                    if isCloudSaveOperationRunning {
                        HStack(spacing: 12) {
                            ProgressView()
                            Text("Syncing saves...")
                                .foregroundStyle(.secondary)
                        }
                        .frame(minHeight: 36)
                    }
                }
                .disabled(!cloudSaveControlsEnabled || isCloudSaveOperationRunning)
                .opacity(cloudSaveControlsEnabled ? 1 : 0.45)
            }
            .dukeXThemedListRowBackground()

            Section("System Files") {
                AssetRow(title: "Flash BIOS", file: store.bios, missingSystemImage: "memorychip")
                AssetRow(title: "MCPX", file: store.mcpx, missingSystemImage: "lock.rectangle")
                AssetRow(title: "EEPROM", file: store.eeprom, missingSystemImage: "key", missingText: "Generated automatically")
                AssetRow(title: "HDD", file: store.hdd, missingSystemImage: "internaldrive")

                Button(action: importSystemFiles) {
                    Label("Import System Files", systemImage: "tray.and.arrow.down")
                }
            }
            .dukeXThemedListRowBackground()

            Section("Communities") {
                CommunityLinkRow(
                    title: "Manic EMU & DukeX Official Discord",
                    detail: "Join the official Manic EMU and DukeX community for support, troubleshooting, updates, and emulator discussion.",
                    imageName: "ManicDukeXCommunityIcon",
                    glyphSize: 40,
                    url: URL(string: "https://discord.gg/manicemu")!
                )

                CommunityLinkRow(
                    title: "XBL: OG Xbox Live Discord",
                    detail: "Find players, events, and help for the xb.live services used by DukeX online play.",
                    imageName: "XBLCommunityIcon",
                    glyphSize: 36,
                    url: URL(string: "https://discord.gg/xbl")!,
                    beforeOpen: {
                        store.unlockLivingOriginalTheme()
                    }
                )
            }
            .dukeXThemedListRowBackground()

            Section {
                VStack(spacing: 4) {
                    Text("DukeX is dedicated to Lily")
                        .font(.footnote.weight(.semibold))
                    Text("Lily, you are loved and remembered")
                        .font(.footnote)
                    Text("11/03/2023")
                        .font(.caption)
                }
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
                .frame(maxWidth: .infinity)
                .padding(.vertical, 8)
                .offset(x: lilyDedicationJiggleOffset)
                .rotationEffect(.degrees(lilyDedicationJiggleAngle))
                .contentShape(Rectangle())
                .onTapGesture {
                    handleLilyDedicationTap()
                }
            }
            .dukeXThemedListRowBackground()
        }
        .dukeXThemedListBackground()
    }

    private func handleLilyDedicationTap() {
        triggerLilyDedicationJiggle()

        guard !store.alwaysRememberedThemeUnlocked else {
            return
        }

        let now = Date()
        if let lastLilyDedicationTapDate,
           now.timeIntervalSince(lastLilyDedicationTapDate) <= 2.0 {
            lilyDedicationTapCount += 1
        } else {
            lilyDedicationTapCount = 1
        }
        self.lastLilyDedicationTapDate = now

        if lilyDedicationTapCount >= 3 {
            store.unlockAlwaysRememberedTheme()
            lilyDedicationTapCount = 0
            lastLilyDedicationTapDate = nil
        }
    }

    private func triggerLilyDedicationJiggle() {
        Task { @MainActor in
            let steps: [(angle: Double, offset: CGFloat, duration: UInt64)] = [
                (-0.8, -1.4, 55_000_000),
                (0.8, 1.4, 70_000_000),
                (-0.4, -0.7, 55_000_000),
                (0.0, 0.0, 80_000_000)
            ]

            for step in steps {
                withAnimation(.easeInOut(duration: Double(step.duration) / 1_000_000_000)) {
                    lilyDedicationJiggleAngle = step.angle
                    lilyDedicationJiggleOffset = step.offset
                }
                try? await Task.sleep(nanoseconds: step.duration)
            }
        }
    }

    private var cloudSaveControlsEnabled: Bool {
        profileStore.isAuthenticatedForCloudServices && !isRuntimeUsingHDD
    }

    private var isRuntimeUsingHDD: Bool {
        runtimeState.usesCoreFiles
    }

    private func pushSavesToCloud() {
        do {
            try store.prepareCloudSaveDirectory()
        } catch {
            store.message = UserMessage(title: "Cloud Save Sync Failed", detail: error.localizedDescription)
            return
        }

        let directoryURL = store.cloudSavesDirectoryURL
        let games = store.games
        let hdd = store.hdd
        let eeprom = store.eeprom
        runCloudSaveOperation(successTitle: "Saves Pushed") { sessionKey in
            let result = try await XBLCloudSaveService().pushLocalSaves(
                sessionKey: sessionKey,
                hdd: hdd,
                eeprom: eeprom,
                cloudSavesDirectoryURL: directoryURL,
                games: games
            )
            return result.pushDetail
        }
    }

    private func pullSavesFromCloud() {
        do {
            try store.prepareCloudSaveDirectory()
        } catch {
            store.message = UserMessage(title: "Cloud Save Sync Failed", detail: error.localizedDescription)
            return
        }

        let directoryURL = store.cloudSavesDirectoryURL
        let hdd = store.hdd
        let eeprom = store.eeprom
        runCloudSaveOperation(successTitle: "Saves Pulled") { sessionKey in
            let result = try await XBLCloudSaveService().pullRemoteSaves(
                sessionKey: sessionKey,
                hdd: hdd,
                eeprom: eeprom,
                cloudSavesDirectoryURL: directoryURL
            )
            return result.pullDetail
        }
    }

    private func runCloudSaveOperation(
        successTitle: String,
        operation: @escaping (String) async throws -> String
    ) {
        guard cloudSaveControlsEnabled else {
            if isRuntimeUsingHDD {
                store.message = UserMessage(
                    title: "Cloud Saves Unavailable",
                    detail: "Stop the emulator before syncing saves so DukeX can safely read and write the Xbox HDD."
                )
            } else {
                store.message = UserMessage(
                    title: "Sign In Required",
                    detail: "Sign in with an xb.live account in the Profile tab to use cloud saves."
                )
            }
            return
        }
        guard !isCloudSaveOperationRunning else {
            return
        }

        isCloudSaveOperationRunning = true
        Task {
            do {
                guard let sessionKey = try InsigniaProfileStore.storedSessionKey(),
                      !sessionKey.isEmpty else {
                    throw CloudSaveSettingsError.missingSession
                }

                let detail = try await operation(sessionKey)
                await MainActor.run {
                    store.message = UserMessage(title: successTitle, detail: detail)
                    isCloudSaveOperationRunning = false
                }
            } catch {
                await MainActor.run {
                    store.message = UserMessage(title: "Cloud Save Sync Failed", detail: error.localizedDescription)
                    isCloudSaveOperationRunning = false
                }
            }
        }
    }
}

private enum CloudSaveSettingsError: LocalizedError {
    case missingSession

    var errorDescription: String? {
        switch self {
        case .missingSession:
            return "The xb.live session is missing. Sign out and sign in again from the Profile tab."
        }
    }
}

private struct CloudSaveActionLabel: View {
    @Environment(\.dukeXTheme) private var theme

    let title: String
    let detail: String
    let systemImage: String

    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: systemImage)
                .foregroundStyle(theme.accentColor)
                .frame(width: 24)

            VStack(alignment: .leading, spacing: 3) {
                Text(title)
                    .foregroundStyle(theme.accentColor)
                Text(detail)
                    .font(.caption)
                    .foregroundStyle(Color(uiColor: .secondaryLabel))
                    .multilineTextAlignment(.leading)
            }

            Spacer(minLength: 0)
        }
        .frame(minHeight: 48)
        .contentShape(Rectangle())
    }
}
