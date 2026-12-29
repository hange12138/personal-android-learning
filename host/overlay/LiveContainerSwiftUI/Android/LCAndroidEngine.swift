// LCAndroidEngine.swift — dlopen wrapper over the AndroidEngine.framework
// UIAddOn plugin (Husk translation layer) in Documents/Tweaks/UIAddOns/
// (see LCAndroidPlugin). LC's TweakLoader already loads it into this
// process at startup when the add-on toggle is on; dlopen'ing the same
// path here just returns the existing handle. No link-time dependency:
// symbols are resolved at runtime so the host builds without pbxproj changes.
import Foundation
import UIKit
import Darwin

enum LCAndroidEngine {
    // MARK: paths (UIAddOn plugin in Documents/Tweaks/UIAddOns/)

    static var frameworkDir: String { LCAndroidPlugin.frameworkURL.path }
    static var anglePath: String { frameworkDir + "/Frameworks/libANGLE-shared.dylib" }
    static var caPath: String { frameworkDir + "/cacert.pem" }
    static var javaRuntimePath: String { frameworkDir + "/java-runtime" }
    static var androidSystemPath: String { frameworkDir + "/android-system" }

    /// Engine available: plugin imported and add-on toggle on.
    static var isAvailable: Bool { LCAndroidPlugin.isEnabled }
    /// True once the plugin image is loaded in this process — either by
    /// TweakLoader at startup (constructor exports lc_android_engine_ready)
    /// or by our own dlopen. Plugin swaps then need an app restart.
    static var isLoaded: Bool {
        handle != nil || dlsym(UnsafeMutableRawPointer(bitPattern: -2), "lc_android_engine_ready") != nil
    }

    // MARK: symbol loading

    private static var handle: UnsafeMutableRawPointer?
    private(set) static var loadError: String?

    @discardableResult
    static func load() -> Bool {
        if handle != nil { return true }
        let path = frameworkDir + "/AndroidEngine"
        guard let h = dlopen(path, RTLD_LAZY | RTLD_GLOBAL) else {
            loadError = dlerror().map { String(cString: $0) } ?? "dlopen failed"
            return false
        }
        handle = h
        return true
    }

    private static func sym<T>(_ name: String, as type: T.Type) -> T? {
        guard load(), let p = dlsym(handle, name) else { return nil }
        return unsafeBitCast(p, to: T.self)
    }

    // MARK: C signatures (husk-tl.h / husk-tl-unity-app.h / husk-tl-aot.h)

    typealias ScanFn = @convention(c) (UnsafePointer<UnsafePointer<CChar>?>?, Int32) -> UnsafeMutablePointer<CChar>?
    typealias FreeFn = @convention(c) (UnsafeMutableRawPointer?) -> Void
    typealias PackageNameFn = @convention(c) (UnsafePointer<CChar>, UnsafeMutablePointer<CChar>, UInt) -> Bool
    typealias OrientationFn = @convention(c) (UnsafePointer<CChar>) -> Int32
    typealias LaunchFn = @convention(c) (UnsafePointer<CChar>, UnsafePointer<CChar>, UnsafeMutableRawPointer?, Int32, Int32, UnsafePointer<CChar>, UnsafePointer<CChar>) -> Bool
    typealias SetRuntimeFn = @convention(c) (UnsafePointer<CChar>, Float) -> Void
    typealias KeyboardCb = @convention(c) (Int32, Int32, Int32) -> Void
    typealias ClipboardSetCb = @convention(c) (UnsafePointer<CChar>?) -> Void
    typealias ClipboardGetCb = @convention(c) () -> UnsafeMutablePointer<CChar>?
    typealias ShareCb = @convention(c) (UnsafePointer<CChar>?) -> Void
    typealias OrientationCb = @convention(c) (Int32) -> Void
    typealias SetHostFn = @convention(c) (KeyboardCb?, ClipboardSetCb?, ClipboardGetCb?, ShareCb?, OrientationCb?) -> Void
    typealias SetInsetsFn = @convention(c) (Int32, Int32, Int32, Int32, Int32) -> Void
    typealias IntFn = @convention(c) (Int32) -> Void
    typealias VoidFn = @convention(c) () -> Void
    typealias WebAttachFn = @convention(c) (UnsafeMutableRawPointer?, UnsafeMutableRawPointer?, Float, Int32) -> Void
    typealias WebHitFn = @convention(c) (Float, Float) -> Int32
    typealias TextFn = @convention(c) (UnsafePointer<CChar>) -> Void
    typealias AddPackageFn = @convention(c) (UnsafePointer<CChar>) -> Void
    typealias SetSystemFilesFn = @convention(c) (UnsafePointer<CChar>, UnsafePointer<CChar>) -> Void
    typealias SetSharedStorageFn = @convention(c) (UnsafePointer<CChar>?) -> Void
    typealias LoadedApkFn = @convention(c) () -> UnsafePointer<CChar>?
    typealias StateFn = @convention(c) () -> Int32
    typealias TouchFn = @convention(c) (Int32, Int32, Float, Float) -> Void
    typealias PausedFn = @convention(c) (Bool) -> Void
    typealias LogFn = @convention(c) () -> UnsafeMutablePointer<CChar>?
    typealias AotProgressCb = @convention(c) (UnsafeMutableRawPointer?, Int32, Int32, UnsafePointer<CChar>?) -> Void
    typealias AotPrepareFn = @convention(c) (UnsafePointer<UnsafePointer<CChar>?>?, Int32, UnsafePointer<CChar>, UnsafePointer<UInt8>?, Int, UnsafePointer<CChar>, UnsafePointer<CChar>, UnsafePointer<CChar>, AotProgressCb?, UnsafeMutableRawPointer?, UnsafeMutablePointer<CChar>, Int) -> Int32
    typealias ChainFn = @convention(c) (UnsafePointer<CChar>) -> Int32
    struct Perf { var fps: Double = 0; var meanMs: Double = 0; var maxMs: Double = 0 }
    typealias PerfFn = @convention(c) (UnsafeMutableRawPointer) -> Void
    typealias SetAotDirFn = @convention(c) (UnsafePointer<CChar>?) -> Void

    // MARK: metadata

    static func scan(apks: [String]) -> [String: Any] {
        guard let scan = sym("husk_tl_scan", as: ScanFn.self),
              let freeFn = sym("husk_tl_free", as: FreeFn.self) else { return [:] }
        let owned = apks.map { strdup($0) }
        defer { owned.forEach { free($0) } }
        let ptrs = owned.map { UnsafePointer<CChar>($0) }
        let raw = ptrs.withUnsafeBufferPointer { scan($0.baseAddress, Int32($0.count)) }
        defer { freeFn(raw) }
        guard let raw,
              let obj = try? JSONSerialization.jsonObject(with: Data(String(cString: raw).utf8)),
              let dict = obj as? [String: Any] else { return [:] }
        return dict
    }

    static func packageName(apk: String) -> String? {
        guard let fn = sym("husk_unity_package_name", as: PackageNameFn.self) else { return nil }
        var buf = [CChar](repeating: 0, count: 256)
        let ok = apk.withCString { fn($0, &buf, UInt(buf.count)) }
        return ok ? String(cString: buf) : nil
    }

    /// 1 portrait, 0 landscape, -1 unknown
    static func orientation(apk: String) -> Int32 {
        guard let fn = sym("husk_apk_orientation", as: OrientationFn.self) else { return -1 }
        return apk.withCString { fn($0) }
    }

    // MARK: state

    /// 0 idle, 1 starting, 2 running, 3 failed, 4 ended
    static var state: Int32 { sym("husk_unity_state", as: StateFn.self)?() ?? 0 }
    static var loadedApk: String? {
        sym("husk_native_loaded_apk", as: LoadedApkFn.self)?().map { String(cString: $0) }
    }
    static var attemptLog: String {
        guard let fn = sym("husk_tl_attempt_log", as: LogFn.self), let raw = fn() else { return "" }
        defer { sym("husk_tl_free", as: FreeFn.self)?(raw) }
        return String(cString: raw)
    }

    /// Frames the engine presented since the last call (husk_unity_perf).
    static var perfFps: Double {
        guard let fn = sym("husk_unity_perf_snapshot", as: PerfFn.self) else { return 0 }
        var perf = Perf(); withUnsafeMutablePointer(to: &perf) { fn(UnsafeMutableRawPointer($0)) }; return perf.fps
    }

    /// Render scale (pixels per point). 1.5 = 流畅 (default), 2 = 清晰, 3 = 原生
    /// (matches a 3x panel 1:1, sharpest text, ~4x the pixels of 1.5x).
    /// Pixel counts at 430x932pt: 1.5x 0.90M, 2x 1.60M (+78%), 3x 3.61M.
    /// The Java UI is software-rendered, so pixel count is the frame-rate lever.
    static var renderScale: CGFloat {
        get {
            let v = UserDefaults.standard.double(forKey: "LCAndroidRenderScale")
            if v > 0 { return CGFloat(v) }
            // ALink-style mode split: free signing has no extended addressing /
            // raised memory limit (省地址/compat), so default to the light 1.5x;
            // with plenty of headroom default to 2x. Engine logs the real mode.
            return os_proc_available_memory() > 3_500_000_000 ? 2 : 1.5
        }
        set { UserDefaults.standard.set(Double(newValue), forKey: "LCAndroidRenderScale") }
    }

    static func touch(phase: Int32, id: Int32, x: Float, y: Float) {
        sym("husk_unity_touch", as: TouchFn.self)?(phase, id, x, y)
    }
    static func setPaused(_ paused: Bool) {
        // Only a live session takes pause/resume: queueing them while idle replays a
        // stale host-pause into the next launch (activity paused, black screen).
        guard state == 1 || state == 2 else { return }
        sym("husk_unity_set_paused", as: PausedFn.self)?(paused)
    }

    /// End the engine session so another (or the same) app can launch in
    /// this process. The render thread's EGL surface is bound to the metal
    /// layer passed at launch; merely pausing and presenting a new view
    /// leaves it drawing into the old, off-screen layer (black screen).
    /// husk_native_unload stops the app/render threads and resets the
    /// session to idle. It joins threads, so it runs off the main thread.
    static func unload() async {
        guard state != 0 else { return }
        // Bounded wait: if the app thread is stuck in guest native code the join
        // inside husk_native_unload can hang; don't trap the user on this screen.
        // The next launch retries unload before starting (state != idle check).
        await withTaskGroup(of: Void.self) { group in
            group.addTask(priority: .userInitiated) {
                await Task.detached(priority: .userInitiated) {
                    sym("husk_native_unload", as: VoidFn.self)?()
                }.value
            }
            group.addTask { try? await Task.sleep(nanoseconds: 10_000_000_000) }
            await group.next()
            group.cancelAll()
        }
    }
    static func back() { sym("husk_java_back", as: VoidFn.self)?() }
    static func insertText(_ s: String) { s.withCString { sym("husk_java_insert_text", as: TextFn.self)?($0) } }
    static func deleteBackward() { sym("husk_java_delete_backward", as: VoidFn.self)?() }
    static func textAction() { sym("husk_java_text_action", as: VoidFn.self)?() }
    static func keyboardClosed() { sym("husk_java_keyboard_closed", as: VoidFn.self)?() }
    static func webHit(x: Float, y: Float) -> Bool {
        (sym("husk_java_web_hit", as: WebHitFn.self)?(x, y) ?? 0) != 0
    }
    static func setInsets(left: Int32, top: Int32, right: Int32, bottom: Int32, keyboard: Int32) {
        sym("husk_java_set_insets", as: SetInsetsFn.self)?(left, top, right, bottom, keyboard)
    }

    // MARK: JIT-less (reuse LiveContainer's imported certificate)

    static var jitlessEnabled: Bool {
        get { UserDefaults.standard.object(forKey: "LCAndroidJITLess") as? Bool ?? true }
        set { UserDefaults.standard.set(newValue, forKey: "LCAndroidJITLess") }
    }

    static var aotCacheDir: URL {
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        return base.appendingPathComponent("JITless", isDirectory: true)
    }

    static var hasCertificate: Bool {
        LCUtils.certificateData() != nil && LCSharedUtils.certificatePassword() != nil
    }

    private static var runtimeLibraries: [String] {
        guard let e = FileManager.default.enumerator(atPath: javaRuntimePath) else { return [] }
        return e.compactMap { $0 as? String }.filter { $0.hasSuffix(".so") }
            .map { javaRuntimePath + "/" + $0 }
    }

    /// Convert the app's (and the Java runtime's) .so libraries to signed
    /// dylibs ahead of time. No-op when JIT-less is off or no certificate is
    /// imported (then launch falls back to needing JIT).
    static func prepareJITLess(apks: [String], progress: @escaping @Sendable (String) -> Void) async throws {
        guard jitlessEnabled, let p12 = LCUtils.certificateData(),
              let password = LCSharedUtils.certificatePassword() else { return }
        guard let prepare = sym("husk_aot_prepare", as: AotPrepareFn.self) else {
            throw NSError(domain: "LCAndroid", code: 1,
                          userInfo: [NSLocalizedDescriptionKey: loadError ?? "engine not loaded"])
        }
        if let exe = Bundle.main.executablePath {
            _ = exe.withCString { sym("husk_codesign_chain_from_executable", as: ChainFn.self)?($0) }
        }
        let ident = Bundle.main.bundleIdentifier ?? "com.kdt.livecontainer"
        // Tag must change when the certificate or bundle id changes so stale
        // signatures are redone (same scheme as Husk's JITLess, signer rev s15).
        let tag = "\(p12.count)-\(ident)-s15"
        let dir = aotCacheDir.path
        try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
        let all = apks + runtimeLibraries
        try await Task.detached(priority: .userInitiated) {
            final class Box { let report: (String) -> Void; init(_ r: @escaping (String) -> Void) { report = r } }
            let box = Box(progress)
            let user = Unmanaged.passRetained(box).toOpaque()
            defer { Unmanaged<Box>.fromOpaque(user).release() }
            var cPaths = all.map { strdup($0) }
            defer { cPaths.forEach { free($0) } }
            var err = [CChar](repeating: 0, count: 300)
            let n = cPaths.withUnsafeMutableBufferPointer { paths -> Int32 in
                paths.baseAddress!.withMemoryRebound(to: UnsafePointer<CChar>?.self, capacity: paths.count) { list in
                    p12.withUnsafeBytes { bytes in
                        prepare(list, Int32(paths.count), dir,
                                bytes.bindMemory(to: UInt8.self).baseAddress, p12.count,
                                password, tag, ident,
                                { user, index, total, lib in
                                    guard let user, let lib else { return }
                                    Unmanaged<Box>.fromOpaque(user).takeUnretainedValue()
                                        .report("正在转换 \(String(cString: lib)) (\(index + 1)/\(total))")
                                }, user, &err, err.count)
                    }
                }
            }
            guard n >= 0 else {
                throw NSError(domain: "LCAndroid", code: 2,
                              userInfo: [NSLocalizedDescriptionKey: String(cString: err)])
            }
        }.value
    }

    private static func prepareLaunchJITLess() {
        guard jitlessEnabled else { return }
        setenv("TL_NO_XMEM", "1", 1)
        aotCacheDir.path.withCString { sym("tl_ld_set_aot_dir", as: SetAotDirFn.self)?($0) }
    }

    // MARK: launch (Java apps — the film/video target)

    /// Host callbacks must be installed before launch; the view owns them.
    static func setHost(keyboard: KeyboardCb?, setClipboard: ClipboardSetCb?,
                        getClipboard: ClipboardGetCb?, share: ShareCb?, orientation: OrientationCb?) {
        sym("husk_java_set_host", as: SetHostFn.self)?(keyboard, setClipboard, getClipboard, share, orientation)
    }

    static func webAttach(screen: UIView, container: UIView, scale: Float, fresh: Bool) {
        sym("husk_java_web_attach", as: WebAttachFn.self)?(
            Unmanaged.passUnretained(screen).toOpaque(),
            Unmanaged.passUnretained(container).toOpaque(), scale, fresh ? 1 : 0)
    }

    @discardableResult
    static func launchJava(apk: String, splits: [String], dataDir: String,
                           layer: CALayer, width: Int, height: Int, density: Float,
                           sharedStorage: String) -> Bool {
        guard load() else { return false }
        // Engine frame pacing follows the display (120 Hz on ProMotion); see engine/patches/0003.
        setenv("TL_REFRESH_HZ", String(UIScreen.main.maximumFramesPerSecond), 1)
        prepareLaunchJITLess()
        for split in splits.prefix(3) {
            split.withCString { sym("husk_native_add_package", as: AddPackageFn.self)?($0) }
        }
        sharedStorage.withCString { sym("husk_native_set_shared_storage", as: SetSharedStorageFn.self)?($0) }
        (androidSystemPath + "/cacerts").withCString { cacerts in
            androidSystemPath.withCString { root in
                sym("husk_native_set_system_files", as: SetSystemFilesFn.self)?(cacerts, root)
            }
        }
        javaRuntimePath.withCString { sym("husk_java_set_runtime", as: SetRuntimeFn.self)?($0, density) }
        sym("husk_java_set_night_mode", as: IntFn.self)?(
            UITraitCollection.current.userInterfaceStyle == .dark ? 1 : 0)
        try? FileManager.default.createDirectory(atPath: dataDir, withIntermediateDirectories: true)
        guard let launch = sym("husk_java_launch", as: LaunchFn.self) else { return false }
        return launch(apk, dataDir, Unmanaged.passUnretained(layer).toOpaque(),
                      Int32(width), Int32(height), anglePath, caPath)
    }
}
