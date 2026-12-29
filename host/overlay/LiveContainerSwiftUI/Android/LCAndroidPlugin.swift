// LCAndroidPlugin.swift — the Android engine as a LiveContainer UIAddOn.
// The host IPA does NOT embed AndroidEngine.framework; the user imports
// AndroidEngine.framework.zip (or the .framework folder) from the "+" menu's
// Android settings, it is unpacked to Documents/Tweaks/UIAddOns/ (LC's
// external add-on folder), re-signed with LiveContainer's imported
// certificate, and from then on LC itself loads it at startup via
// TweakLoader: it appears in Settings → Add-ons with a toggle (disable =
// rename to .disabled). The framework's constructor registers its settings
// page; the host overlay only keeps the Apps-grid integration and dlopens
// the same file for the husk_* symbols. Updating the engine = import a
// newer zip, no IPA rebuild.
import Foundation
import Compression

enum LCAndroidPlugin {
    /// Documents/Tweaks/UIAddOns/ — LC's external add-on folder
    /// (LCAddOn.folderName; scanned by Settings → Add-ons, loaded by
    /// TweakLoader into the host process at startup).
    static var root: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("Tweaks/UIAddOns", isDirectory: true)
    }
    static var frameworkURL: URL {
        root.appendingPathComponent("AndroidEngine.framework", isDirectory: true)
    }
    /// LC's add-on toggle renames the bundle to .disabled; TweakLoader
    /// skips it on next launch.
    static var disabledFrameworkURL: URL {
        root.appendingPathComponent("AndroidEngine.framework.disabled", isDirectory: true)
    }
    /// Pre-UIAddOn location (Build ≤7); migrated on first use.
    private static var legacyFrameworkURL: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("AndroidEngine/AndroidEngine.framework", isDirectory: true)
    }

    private static func isFramework(at url: URL) -> Bool {
        FileManager.default.fileExists(atPath: url.appendingPathComponent("AndroidEngine").path)
            && FileManager.default.fileExists(atPath: url.appendingPathComponent("Info.plist").path)
    }
    /// Installed and enabled (toggle on in Settings → Add-ons).
    static var isEnabled: Bool { isFramework(at: frameworkURL) }
    /// Installed but toggled off (.disabled rename).
    static var isDisabled: Bool { !isEnabled && isFramework(at: disabledFrameworkURL) }
    static var isInstalled: Bool { isEnabled || isDisabled }

    /// One-time move from Documents/AndroidEngine/ to Tweaks/UIAddOns/ so
    /// existing installs become proper add-ons without re-importing.
    /// Call from UI entry points before reading plugin state.
    static func migrateLegacyIfNeeded() {
        let fm = FileManager.default
        guard !isInstalled, isFramework(at: legacyFrameworkURL) else { return }
        do {
            try fm.createDirectory(at: root, withIntermediateDirectories: true)
            try fm.moveItem(at: legacyFrameworkURL, to: frameworkURL)
            try? fm.removeItem(at: legacyFrameworkURL.deletingLastPathComponent())
        } catch {
            // Leave the legacy copy in place; import flow still works and
            // ensureReady will report the plugin as not imported.
        }
    }

    /// Version from the plugin's Info.plist ("1.0 (1)"), nil if not installed.
    private static var installedFrameworkURL: URL {
        isEnabled ? frameworkURL : disabledFrameworkURL
    }

    static var version: String? {
        guard let plist = NSDictionary(contentsOf: installedFrameworkURL.appendingPathComponent("Info.plist"))
        else { return nil }
        let short = plist["CFBundleShortVersionString"] as? String
        let build = plist["CFBundleVersion"] as? String
        switch (short, build) {
        case let (s?, b?) where s != b: return "\(s) (\(b))"
        case let (s?, _): return s
        case let (_, b?): return b
        default: return "未知版本"
        }
    }

    static var bundleIdentifier: String? {
        (NSDictionary(contentsOf: installedFrameworkURL.appendingPathComponent("Info.plist"))?["CFBundleIdentifier"])
            as? String
    }

    // MARK: signing state

    /// Tag of the certificate+bundle-id the plugin was last signed with.
    /// Free-ID certificates rotate every 7 days; a stale tag means the
    /// plugin (and ANGLE) must be re-signed before dlopen or library
    /// validation rejects it.
    private static var signedTag: String? {
        get { UserDefaults.standard.string(forKey: "LCAndroidPluginSignedTag") }
        set { UserDefaults.standard.set(newValue, forKey: "LCAndroidPluginSignedTag") }
    }
    static var currentTag: String? {
        guard let p12 = LCUtils.certificateData() else { return nil }
        return "\(p12.count)-\(Bundle.main.bundleIdentifier ?? "")"
    }
    static var needsSigning: Bool {
        guard isEnabled else { return false }
        guard let current = currentTag else { return false } // no cert: cannot sign
        return signedTag != current
    }

    /// Re-sign every Mach-O in the plugin (framework binary + nested
    /// libANGLE-shared.dylib + any others) with LC's imported certificate.
    /// LCUtils.signAppBundle walks the bundle recursively, deepest first —
    /// the same signer LC uses for guest apps and tweaks. The signing
    /// identifier becomes LC's bundle id, matching the host process, which
    /// is what library validation wants for dlopen.
    static func sign(progress: @escaping @Sendable (String) -> Void) async throws {
        guard LCAndroidEngine.hasCertificate else {
            throw pluginError("未导入签名证书：先在「设置」里导入证书，插件才能重签加载。")
        }
        progress("正在重签引擎插件…")
        try await withCheckedThrowingContinuation { (c: CheckedContinuation<Void, Error>) in
            _ = LCUtils.signAppBundle(with: frameworkURL) { success, error in
                if success { c.resume() }
                else { c.resume(throwing: error ?? pluginError("插件重签失败")) }
            }
        }
        signedTag = currentTag
    }

    /// Call before dlopen: installs must exist and signature must be fresh.
    static func ensureReady(progress: @escaping @Sendable (String) -> Void) async throws {
        migrateLegacyIfNeeded()
        if isDisabled {
            throw pluginError("引擎插件未启用：到「设置 → 插件管理」打开 AndroidEngine 的开关，并重启 LiveContainer。")
        }
        guard isEnabled else {
            throw pluginError("未导入引擎插件：点右上角 + → 安卓设置 → 导入引擎插件，选择 AndroidEngine.framework.zip。")
        }
        if needsSigning { try await sign(progress: progress) }
    }

    // MARK: import / update / delete

    /// Import AndroidEngine.framework.zip (or a .framework folder).
    /// Unpacks to a staging dir, validates structure, swaps into place
    /// (old plugin kept until the new one is verified), then re-signs.
    /// If the engine is already loaded in this process the swap still
    /// happens on disk but takes effect after restarting LiveContainer.
    static func importPlugin(from url: URL,
                             progress: @escaping @Sendable (String) -> Void) async throws {
        let fm = FileManager.default
        let staging = fm.temporaryDirectory
            .appendingPathComponent("engine-plugin-\(UUID().uuidString)", isDirectory: true)
        defer { try? fm.removeItem(at: staging) }
        try fm.createDirectory(at: staging, withIntermediateDirectories: true)

        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }

        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: url.path, isDirectory: &isDir) else {
            throw pluginError("选中的文件不存在")
        }
        let stagedFramework: URL
        if isDir.boolValue {
            guard url.lastPathComponent == "AndroidEngine.framework" else {
                throw pluginError("请选择 AndroidEngine.framework 文件夹或 AndroidEngine.framework.zip")
            }
            progress("正在拷贝引擎插件…")
            stagedFramework = staging.appendingPathComponent("AndroidEngine.framework", isDirectory: true)
            try await Task.detached(priority: .userInitiated) {
                try FileManager.default.copyItem(at: url, to: stagedFramework)
            }.value
        } else {
            progress("正在解压引擎插件…")
            let zipCopy = staging.appendingPathComponent("plugin.zip")
            try fm.copyItem(at: url, to: zipCopy)
            stagedFramework = staging.appendingPathComponent("AndroidEngine.framework", isDirectory: true)
            try await Task.detached(priority: .userInitiated) {
                try LCAndroidZip.extract(zip: zipCopy, frameworkTo: stagedFramework)
            }.value
        }

        try validate(stagedFramework)

        progress("正在安装引擎插件…")
        migrateLegacyIfNeeded()
        try fm.createDirectory(at: root, withIntermediateDirectories: true)
        // Preserve the add-on toggle state across updates: a disabled
        // plugin stays disabled until the user flips it back on.
        let wasDisabled = isDisabled
        let backup = root.appendingPathComponent(".previous.framework", isDirectory: true)
        try? fm.removeItem(at: backup)
        let existing = wasDisabled ? disabledFrameworkURL : frameworkURL
        if fm.fileExists(atPath: existing.path) {
            try fm.moveItem(at: existing, to: backup)
        }
        do {
            try fm.moveItem(at: stagedFramework, to: frameworkURL)
        } catch {
            if fm.fileExists(atPath: backup.path) {
                try? fm.moveItem(at: backup, to: existing) // roll back
            }
            throw error
        }
        try? fm.removeItem(at: backup)
        signedTag = nil
        // Recursive sign covers the nested ANGLE dylib; LC's own
        // signTweaks only signs a framework's main binary, so importing
        // through here (not dropping the folder in Files) matters.
        try await sign(progress: progress)
        if wasDisabled {
            try fm.moveItem(at: frameworkURL, to: disabledFrameworkURL)
        }
    }

    static func delete() throws {
        let fm = FileManager.default
        for url in [frameworkURL, disabledFrameworkURL] where fm.fileExists(atPath: url.path) {
            try fm.removeItem(at: url)
        }
        signedTag = nil
    }

    private static func validate(_ framework: URL) throws {
        let fm = FileManager.default
        let required = ["AndroidEngine", "Info.plist", "cacert.pem",
                        "Frameworks/libANGLE-shared.dylib", "java-runtime", "android-system"]
        for rel in required where !fm.fileExists(atPath: framework.appendingPathComponent(rel).path) {
            throw pluginError("插件包不完整，缺少 \(rel)，请确认选的是 AndroidEngine.framework.zip")
        }
        guard let plist = NSDictionary(contentsOf: framework.appendingPathComponent("Info.plist")),
              let executable = plist["CFBundleExecutable"] as? String, executable == "AndroidEngine"
        else {
            throw pluginError("插件 Info.plist 无效（CFBundleExecutable 不是 AndroidEngine）")
        }
    }

    static func pluginError(_ message: String) -> NSError {
        NSError(domain: "LCAndroidPlugin", code: 1,
                userInfo: [NSLocalizedDescriptionKey: message])
    }
}

// MARK: - Minimal ZIP extractor (stored + raw DEFLATE, central directory)

/// Extracts only entries under AndroidEngine.framework/ from the plugin
/// zip. Path traversal is rejected; entries are size-capped. The plugin
/// zip is produced by `zip -qry` in CI (no zip64 at this size, no
/// encryption), which this covers.
enum LCAndroidZip {
    static func extract(zip: URL, frameworkTo dest: URL) throws {
        let fm = FileManager.default
        guard let data = try? Data(contentsOf: zip, options: .mappedIfSafe), data.count > 22 else {
            throw LCAndroidPlugin.pluginError("读不了插件 zip 文件")
        }
        func u16(_ o: Int) -> Int { Int(data[o]) | Int(data[o + 1]) << 8 }
        func u32(_ o: Int) -> Int { u16(o) | u16(o + 2) << 16 }
        var eocd = -1
        for o in stride(from: data.count - 22, through: max(0, data.count - 22 - 65536), by: -1)
        where u32(o) == 0x06054b50 { eocd = o; break }
        guard eocd >= 0 else { throw LCAndroidPlugin.pluginError("不是有效的 zip 文件") }
        let count = u16(eocd + 10)
        guard count > 0, count < 100_000 else {
            throw LCAndroidPlugin.pluginError("插件 zip 条目数异常")
        }
        var extracted = 0
        var o = u32(eocd + 16)
        for _ in 0..<count {
            guard o + 46 <= data.count, u32(o) == 0x02014b50 else { break }
            let method = u16(o + 10), compressed = u32(o + 20), raw = u32(o + 24)
            let nameLen = u16(o + 28), extraLen = u16(o + 30), commentLen = u16(o + 32)
            let local = u32(o + 42)
            guard o + 46 + nameLen <= data.count else { break }
            let name = String(bytes: data[(o + 46)..<(o + 46 + nameLen)], encoding: .utf8) ?? ""
            o += 46 + nameLen + extraLen + commentLen

            guard name.hasPrefix("AndroidEngine.framework/"),
                  !name.contains(".."), !name.hasPrefix("/") else { continue }
            let rel = String(name.dropFirst("AndroidEngine.framework/".count))
            if rel.isEmpty { continue }
            let target = dest.appendingPathComponent(rel)
            if name.hasSuffix("/") {
                try fm.createDirectory(at: target, withIntermediateDirectories: true)
                continue
            }
            guard raw < 512_000_000, local + 30 <= data.count, u32(local) == 0x04034b50 else {
                throw LCAndroidPlugin.pluginError("插件 zip 条目损坏：\(name)")
            }
            let start = local + 30 + u16(local + 26) + u16(local + 28)
            guard start + compressed <= data.count else {
                throw LCAndroidPlugin.pluginError("插件 zip 条目损坏：\(name)")
            }
            let payload = data[start..<(start + compressed)]
            let contents: Data
            switch method {
            case 0:
                contents = Data(payload)
            case 8:
                var out = [UInt8](repeating: 0, count: raw)
                let written = payload.withUnsafeBytes { src in
                    compression_decode_buffer(&out, raw,
                                              src.bindMemory(to: UInt8.self).baseAddress!,
                                              compressed, nil, COMPRESSION_ZLIB)
                }
                guard written == raw else {
                    throw LCAndroidPlugin.pluginError("插件 zip 解压失败：\(name)")
                }
                contents = Data(out)
            default:
                throw LCAndroidPlugin.pluginError("插件 zip 用了不支持的压缩方式（\(method)）")
            }
            try fm.createDirectory(at: target.deletingLastPathComponent(),
                                   withIntermediateDirectories: true)
            try contents.write(to: target)
            extracted += 1
        }
        guard extracted > 0 else {
            throw LCAndroidPlugin.pluginError("zip 里没有 AndroidEngine.framework，请选对文件")
        }
    }
}
