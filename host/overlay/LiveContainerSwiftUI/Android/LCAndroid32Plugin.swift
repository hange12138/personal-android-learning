// LCAndroid32Plugin.swift — reserved interface for 32-bit (armeabi-v7a)
// support as a separate, optional plugin. The 32-bit translation itself is
// NOT implemented yet; this file only defines:
//   1. ABI detection at APK import time (which lib/<abi>/ folders exist),
//   2. local discovery of an Android32 plugin package in LC's plugin
//      folders (no cloud download — the user drops the folder in Files),
//   3. the dlopen entry-point contract the future plugin must export.
// Convention is documented in docs/PLUGIN-32BIT.md. When the plugin is
// present and exports the contract, 32-bit apps launch through the normal
// engine path with TL_ABI_ROUTE=arm32-plugin set (see LCAndroidEngine);
// when absent, launching a 32-bit app shows a friendly prompt instead of
// crashing inside the 64-bit loader.
import Foundation
import Darwin

// MARK: - ABI classification

enum LCAndroidABI {
    /// Native ABIs found under lib/<abi>/ across base + split APKs,
    /// e.g. ["arm64-v8a"], ["armeabi-v7a"], [] for pure-Java apps.
    static func detect(apks: [String]) -> [String] {
        var found: Set<String> = []
        for apk in apks {
            guard let zip = LCAndroidApkZip(path: apk) else { continue }
            for name in zip.entryNames {
                // lib/<abi>/<lib>.so — ABI splits carry exactly this layout.
                let parts = name.split(separator: "/")
                if parts.count == 3, parts[0] == "lib", parts[2].hasSuffix(".so") {
                    found.insert(String(parts[1]))
                }
            }
        }
        return found.sorted()
    }

    static func hasArm64(_ abis: [String]) -> Bool { abis.contains("arm64-v8a") }
    static func hasArm32(_ abis: [String]) -> Bool {
        abis.contains("armeabi-v7a") || abis.contains("armeabi")
    }
    /// Needs the 32-bit plugin: ships 32-bit native code and no arm64
    /// build to fall back to. Pure-Java apps (no lib/) run on the normal
    /// 64-bit route; dual-ABI apps prefer arm64.
    static func needs32Plugin(_ abis: [String]) -> Bool {
        hasArm32(abis) && !hasArm64(abis)
    }
}

// MARK: - Plugin discovery (local folders only)

enum LCAndroid32Plugin {
    /// Reserved ABI contract version. Bump when the entry symbols change;
    /// the host refuses plugins reporting a different version.
    static let contractVersion: Int32 = 1
    static let bundleName = "Android32.framework"
    static let executableName = "Android32"
    /// Info.plist marker identifying the package as the 32-bit plugin.
    static let kindKey = "LCAndroidPluginKind"
    static let kindValue = "android32"
    static let versionKey = "LCAndroid32ABIVersion"

    /// Search roots, in order: LC's UIAddOns folder (same place as the
    /// engine plugin, toggleable in Settings → Add-ons) and a dedicated
    /// Documents/AndroidPlugins/ folder for drop-in packages.
    static var searchRoots: [URL] {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return [
            docs.appendingPathComponent("Tweaks/UIAddOns", isDirectory: true),
            docs.appendingPathComponent("AndroidPlugins", isDirectory: true),
        ]
    }

    struct Package {
        let url: URL          // Android32.framework folder
        let disabled: Bool    // .disabled rename (LC add-on toggle off)
        var executablePath: String { url.appendingPathComponent(executableName).path }
        var version: String? {
            let plist = NSDictionary(contentsOf: url.appendingPathComponent("Info.plist"))
            return plist?["CFBundleShortVersionString"] as? String
        }
    }

    private static func package(at url: URL, disabled: Bool) -> Package? {
        let fm = FileManager.default
        guard fm.fileExists(atPath: url.appendingPathComponent(executableName).path),
              let plist = NSDictionary(contentsOf: url.appendingPathComponent("Info.plist")),
              plist[kindKey] as? String == kindValue,
              (plist["CFBundleExecutable"] as? String) == executableName
        else { return nil }
        return Package(url: url, disabled: disabled)
    }

    /// First matching package across the search roots (enabled wins over
    /// disabled within the same root order).
    static func discover() -> Package? {
        var disabledFound: Package?
        for root in searchRoots {
            if let pkg = package(at: root.appendingPathComponent(bundleName, isDirectory: true),
                                 disabled: false) {
                return pkg
            }
            if disabledFound == nil {
                disabledFound = package(
                    at: root.appendingPathComponent(bundleName + ".disabled", isDirectory: true),
                    disabled: true)
            }
        }
        return disabledFound
    }

    static var isInstalled: Bool { discover() != nil }
    static var isEnabled: Bool { discover().map { !$0.disabled } ?? false }

    /// User-facing prompt when a 32-bit app is launched without the plugin.
    /// Local drop-in only — no download flow.
    static let missingMessage =
        "这是 32 位（armeabi-v7a）应用，需要 32 位插件才能运行。"
        + "请将 32 位插件（Android32.framework）放入插件文件夹"
        + "（文件 → LiveContainer → Tweaks → UIAddOns，或 Documents/AndroidPlugins），"
        + "重启 LiveContainer 后再打开。"
    static let disabledMessage =
        "32 位插件已放入但未启用：到「设置 → 插件管理」打开 Android32 的开关，并重启 LiveContainer。"

    // MARK: entry-point contract (dlopen)

    // int32_t lc_android32_abi_version(void)
    typealias AbiVersionFn = @convention(c) () -> Int32
    // int32_t lc_android32_init(const char *engine_framework_dir)
    // Returns 0 on success. Called once before the first 32-bit launch;
    // the plugin registers its translator with the engine from here.
    typealias InitFn = @convention(c) (UnsafePointer<CChar>) -> Int32
    // Reserved launch entry, signature mirrors husk_java_launch so the
    // host can route 32-bit launches to the plugin unchanged later:
    // bool lc_android32_launch(const char *apk, const char *data_dir,
    //                          void *metal_layer, int width, int height,
    //                          const char *angle_path, const char *ca_path)
    typealias LaunchFn = @convention(c) (UnsafePointer<CChar>, UnsafePointer<CChar>,
                                        UnsafeMutableRawPointer?, Int32, Int32,
                                        UnsafePointer<CChar>, UnsafePointer<CChar>) -> Bool

    private static var handle: UnsafeMutableRawPointer?
    private(set) static var loadError: String?
    private static var initialized = false

    /// dlopen the discovered plugin and verify the contract. Returns the
    /// package on success; throws a user-facing error otherwise.
    @discardableResult
    static func load() throws -> Package {
        guard let pkg = discover() else {
            throw LCAndroidPlugin.pluginError(missingMessage)
        }
        if pkg.disabled {
            throw LCAndroidPlugin.pluginError(disabledMessage)
        }
        if handle == nil {
            guard let h = dlopen(pkg.executablePath, RTLD_LAZY | RTLD_GLOBAL) else {
                loadError = dlerror().map { String(cString: $0) } ?? "dlopen failed"
                throw LCAndroidPlugin.pluginError("32 位插件加载失败：\(loadError ?? "未知错误")")
            }
            handle = h
        }
        guard let versionSym = dlsym(handle, "lc_android32_abi_version") else {
            throw LCAndroidPlugin.pluginError("32 位插件缺少入口符号 lc_android32_abi_version，插件包可能不完整。")
        }
        let version = unsafeBitCast(versionSym, to: AbiVersionFn.self)()
        guard version == contractVersion else {
            throw LCAndroidPlugin.pluginError(
                "32 位插件接口版本不匹配（插件 \(version)，需要 \(contractVersion)），请更新插件。")
        }
        return pkg
    }

    /// Load + one-time init. Call before launching a 32-bit app.
    static func ensureReady() throws {
        let pkg = try load()
        guard !initialized else { return }
        if let initSym = dlsym(handle, "lc_android32_init") {
            let rc = LCAndroidPlugin.frameworkURL.path.withCString {
                unsafeBitCast(initSym, to: InitFn.self)($0)
            }
            guard rc == 0 else {
                throw LCAndroidPlugin.pluginError("32 位插件初始化失败（\(rc)）。")
            }
        }
        _ = pkg
        initialized = true
        // Engine-side ABI routing reads this (husk-tl-abi-route.h).
        setenv("TL_ABI_ROUTE", "arm32-plugin", 1)
        setenv("TL_ANDROID32_PLUGIN", pkg.url.path, 1)
    }

    /// Reserved plugin launch entry, nil until a plugin exports it.
    /// The host currently launches through the engine with TL_ABI_ROUTE
    /// set; once the plugin implements lc_android32_launch the host can
    /// prefer it without changing call sites.
    static var launchFn: LaunchFn? {
        guard let handle, let sym = dlsym(handle, "lc_android32_launch") else { return nil }
        return unsafeBitCast(sym, to: LaunchFn.self)
    }
}
