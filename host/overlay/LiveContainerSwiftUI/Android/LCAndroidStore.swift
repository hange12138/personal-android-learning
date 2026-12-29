// LCAndroidStore.swift — imported APKs under Documents/AndroidApps/<package>/
import Foundation
import Combine
import UIKit
import Compression

struct LCAndroidApp: Identifiable {
    let packageName: String
    var label: String
    var engine: String?
    var orientation: Int32  // 1 portrait, 0 landscape, -1 unknown
    var metaVersion: Int = 0
    /// Native ABIs from lib/<abi>/ at import (meta.json "abis").
    var abis: [String] = []
    /// 32-bit-only native app: needs the optional Android32 plugin
    /// (LCAndroid32Plugin) to launch.
    var needs32Plugin: Bool { LCAndroidABI.needs32Plugin(abis) }
    var id: String { packageName }
    /// Real app name; if metadata parsing found none, the package's last
    /// component beats showing the whole package name in the grid.
    var displayLabel: String {
        label == packageName ? (packageName.split(separator: ".").last.map(String.init) ?? label) : label
    }

    var dir: URL { LCAndroidStore.root.appendingPathComponent(packageName, isDirectory: true) }
    var baseApk: String { dir.appendingPathComponent("base.apk").path }
    var splits: [String] {
        let names = (try? FileManager.default.contentsOfDirectory(atPath: dir.path)) ?? []
        return names.filter { $0.hasPrefix("split") && $0.hasSuffix(".apk") }
            .sorted().map { dir.appendingPathComponent($0).path }
    }
    var allApks: [String] { [baseApk] + splits }
    var dataDir: String { dir.appendingPathComponent("data", isDirectory: true).path }
    /// Launcher icon extracted from the APK at import time (icon.png).
    var iconImage: UIImage? {
        UIImage(contentsOfFile: dir.appendingPathComponent("icon.png").path)
    }
}

@MainActor
final class LCAndroidStore: ObservableObject {
    static let shared = LCAndroidStore()
    @Published var apps: [LCAndroidApp] = []
    @Published var busy: String?
    @Published var lastError: String?
    /// Non-fatal notice after import (e.g. 32-bit app needs the plugin).
    @Published var lastNotice: String?

    nonisolated static var root: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("AndroidApps", isDirectory: true)
    }
    nonisolated static var sharedStorage: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("AndroidShared", isDirectory: true)
    }

    private init() {
        LCAndroidLog.recoverCrashedSessions(root: Self.root)
        reload()
    }

    func reload() {
        let fm = FileManager.default
        try? fm.createDirectory(at: Self.root, withIntermediateDirectories: true)
        try? fm.createDirectory(at: Self.sharedStorage, withIntermediateDirectories: true)
        let dirs = (try? fm.contentsOfDirectory(at: Self.root, includingPropertiesForKeys: nil,
                                                options: [.skipsHiddenFiles])) ?? []
        apps = dirs.compactMap { dir in
            guard fm.fileExists(atPath: dir.appendingPathComponent("base.apk").path) else { return nil }
            var app = LCAndroidApp(packageName: dir.lastPathComponent,
                                   label: dir.lastPathComponent, engine: nil, orientation: -1)
            if let data = try? Data(contentsOf: dir.appendingPathComponent("meta.json")),
               let meta = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
                app.label = meta["label"] as? String ?? app.label
                app.engine = meta["engine"] as? String
                app.orientation = Int32(meta["orientation"] as? Int ?? -1)
                app.metaVersion = meta["metaVersion"] as? Int ?? 0
                app.abis = meta["abis"] as? [String] ?? []
            }
            return app
        }.sorted { $0.displayLabel.localizedCaseInsensitiveCompare($1.displayLabel) == .orderedAscending }
        backfillMetadata()
    }

    /// Apps imported before manifest/arsc parsing existed show their package
    /// name and no icon; re-read name+icon from the stored APKs once.
    private var backfilling = false
    private func backfillMetadata() {
        let stale = apps.filter { $0.metaVersion < 3 }
        guard !stale.isEmpty, !backfilling else { return }
        backfilling = true
        Task.detached(priority: .utility) {
            for app in stale {
                let described = LCAndroidApkDescribe.describe(apks: app.allApks)
                if let icon = described.iconPNG {
                    try? icon.write(to: app.dir.appendingPathComponent("icon.png"))
                }
                let metaURL = app.dir.appendingPathComponent("meta.json")
                var meta = (try? Data(contentsOf: metaURL))
                    .flatMap { try? JSONSerialization.jsonObject(with: $0) as? [String: Any] } ?? [:]
                if let label = described.label { meta["label"] = label }
                if meta["abis"] == nil { meta["abis"] = LCAndroidABI.detect(apks: app.allApks) }
                meta["metaVersion"] = 3
                if let data = try? JSONSerialization.data(withJSONObject: meta, options: [.prettyPrinted]) {
                    try? data.write(to: metaURL)
                }
            }
            await MainActor.run {
                LCAndroidStore.shared.backfilling = false
                LCAndroidStore.shared.reload()
            }
        }
    }

    /// Import one or more APK files (base + splits picked together, or a
    /// single APK). Files are copied; the originals are untouched.
    func importApks(_ urls: [URL]) async {
        busy = "正在导入…"
        defer { busy = nil }
        let fm = FileManager.default
        // Copy to a staging folder first (security-scoped access ends early).
        let staging = fm.temporaryDirectory.appendingPathComponent("apk-import-\(UUID().uuidString)", isDirectory: true)
        do {
            try fm.createDirectory(at: staging, withIntermediateDirectories: true)
            var staged: [String] = []
            for url in urls {
                let scoped = url.startAccessingSecurityScopedResource()
                defer { if scoped { url.stopAccessingSecurityScopedResource() } }
                let dest = staging.appendingPathComponent(url.lastPathComponent)
                try fm.copyItem(at: url, to: dest)
                staged.append(dest.path)
            }
            guard LCAndroidEngine.load() else {
                throw NSError(domain: "LCAndroid", code: 3, userInfo: [
                    NSLocalizedDescriptionKey: "引擎未加载：\(LCAndroidEngine.loadError ?? "未知错误")"])
            }
            // Base APK = the one whose package reads and which is not a split;
            // fall back to the largest file.
            var base: String?
            var package: String?
            for path in staged {
                if let pkg = LCAndroidEngine.packageName(apk: path),
                   !URL(fileURLWithPath: path).lastPathComponent.lowercased().contains("split") {
                    base = path; package = pkg; break
                }
            }
            if base == nil {
                base = staged.max { a, b in
                    let sa = (try? fm.attributesOfItem(atPath: a)[.size] as? Int) ?? 0
                    let sb = (try? fm.attributesOfItem(atPath: b)[.size] as? Int) ?? 0
                    return sa < sb
                }
                package = base.flatMap { LCAndroidEngine.packageName(apk: $0) }
            }
            guard let base, let package else {
                throw NSError(domain: "LCAndroid", code: 4, userInfo: [
                    NSLocalizedDescriptionKey: "读不出 APK 包名，文件可能损坏或不是 APK"])
            }
            let dir = Self.root.appendingPathComponent(package, isDirectory: true)
            try fm.createDirectory(at: dir, withIntermediateDirectories: true)
            let baseDest = dir.appendingPathComponent("base.apk")
            if fm.fileExists(atPath: baseDest.path) { try fm.removeItem(at: baseDest) }
            try fm.copyItem(atPath: base, toPath: baseDest.path)
            var splitIndex = 0
            for path in staged where path != base {
                splitIndex += 1
                let dest = dir.appendingPathComponent("split-\(splitIndex).apk")
                if fm.fileExists(atPath: dest.path) { try fm.removeItem(at: dest) }
                try fm.copyItem(atPath: path, toPath: dest.path)
            }
            let apks = [baseDest.path] + (0..<splitIndex).map {
                dir.appendingPathComponent("split-\($0 + 1).apk").path
            }
            // Real name + icon from manifest/resources.arsc. husk_tl_scan's
            // JSON has no label/icon fields at all (verdict/engine/libraries
            // only), so reading report["label"] always fell back to package.
            let described = LCAndroidApkDescribe.describe(apks: apks)
            if let icon = described.iconPNG {
                try? icon.write(to: dir.appendingPathComponent("icon.png"))
            }
            let report = LCAndroidEngine.scan(apks: apks)
            let abis = LCAndroidABI.detect(apks: apks)
            let meta: [String: Any] = [
                "label": described.label ?? package,
                "metaVersion": 3,
                "abis": abis,
                "engine": (report["engine"] as? String) ?? "Java",
                "orientation": Int(LCAndroidEngine.orientation(apk: baseDest.path)),
                "report": report,
            ]
            if let data = try? JSONSerialization.data(withJSONObject: meta, options: [.prettyPrinted]) {
                try? data.write(to: dir.appendingPathComponent("meta.json"))
            }
            reload()
            if LCAndroidABI.needs32Plugin(abis), !LCAndroid32Plugin.isEnabled {
                lastNotice = "已安装 32 位应用「\(described.label ?? package)」。"
                    + LCAndroid32Plugin.missingMessage
            }
        } catch {
            lastError = error.localizedDescription
        }
        try? fm.removeItem(at: staging)
    }

    func delete(_ app: LCAndroidApp) {
        try? FileManager.default.removeItem(at: app.dir)
        reload()
    }
}

// MARK: - Minimal ZIP reader (APKs are ZIPs; entry names may be shrunk)

/// Resource-shrunk APKs rename res files (res/BW.xml, res/oh.png), so the
/// icon can only be found by resolving manifest -> resources.arsc -> entry,
/// never by guessing file names. This reads named entries for that walk.
struct LCAndroidApkZip {
    /// All central-directory entry names (ABI detection scans lib/<abi>/).
    var entryNames: [String] { Array(entries.keys) }
    private let data: Data
    private struct Entry { var method: Int; var compressed: Int; var raw: Int; var local: Int }
    private var entries: [String: Entry] = [:]

    init?(path: String) {
        guard let data = try? Data(contentsOf: URL(fileURLWithPath: path), options: .mappedIfSafe),
              data.count > 22 else { return nil }
        self.data = data
        func u16(_ o: Int) -> Int { Int(data[o]) | Int(data[o + 1]) << 8 }
        func u32(_ o: Int) -> Int { u16(o) | u16(o + 2) << 16 }
        var eocd = -1
        for o in stride(from: data.count - 22, through: max(0, data.count - 22 - 65536), by: -1)
        where u32(o) == 0x06054b50 { eocd = o; break }
        guard eocd >= 0 else { return nil }
        var o = u32(eocd + 16)
        for _ in 0..<u16(eocd + 10) {
            guard o + 46 <= data.count, u32(o) == 0x02014b50 else { break }
            let nameLen = u16(o + 28), extraLen = u16(o + 30), commentLen = u16(o + 32)
            let name = String(bytes: data[(o + 46)..<(o + 46 + nameLen)], encoding: .utf8) ?? ""
            entries[name] = Entry(method: u16(o + 10), compressed: u32(o + 20),
                                  raw: u32(o + 24), local: u32(o + 42))
            o += 46 + nameLen + extraLen + commentLen
        }
        if entries.isEmpty { return nil }
    }

    func entry(named name: String, limit: Int) -> Data? {
        guard let e = entries[name], e.raw >= 0, e.raw <= limit,
              e.local + 30 <= data.count else { return nil }
        func u16(_ o: Int) -> Int { Int(data[o]) | Int(data[o + 1]) << 8 }
        func u32(_ o: Int) -> Int { u16(o) | u16(o + 2) << 16 }
        guard u32(e.local) == 0x04034b50 else { return nil }
        let start = e.local + 30 + u16(e.local + 26) + u16(e.local + 28)
        guard start + e.compressed <= data.count else { return nil }
        let payload = data[start..<(start + e.compressed)]
        switch e.method {
        case 0: return Data(payload)
        case 8: // raw DEFLATE
            var out = [UInt8](repeating: 0, count: e.raw)
            let written = payload.withUnsafeBytes { src in
                compression_decode_buffer(&out, e.raw,
                                          src.bindMemory(to: UInt8.self).baseAddress!,
                                          e.compressed, nil, COMPRESSION_ZLIB)
            }
            return written == e.raw ? Data(out) : nil
        default: return nil
        }
    }

    /// Last-resort icon: largest launcher-ish bitmap by name. Only hits
    /// unshrunk APKs; the arsc walk above is the real path.
    func heuristicIcon() -> Data? {
        var best: (score: Int, name: String)?
        for (name, e) in entries {
            let lower = name.lowercased()
            guard lower.hasSuffix(".png") || lower.hasSuffix(".webp"),
                  lower.contains("launcher") || lower.contains("icon"),
                  e.raw > 0, e.raw < 4_000_000 else { continue }
            var score = e.raw
            if lower.contains("mipmap") { score += 10_000_000 }
            if lower.contains("xxxhdpi") || lower.contains("anydpi") { score += 3_000_000 }
            else if lower.contains("xxhdpi") { score += 2_000_000 }
            else if lower.contains("xhdpi") { score += 1_000_000 }
            if lower.contains("round") { score += 500_000 }
            if best == nil || score > best!.score { best = (score, name) }
        }
        return best.flatMap { entry(named: $0.name, limit: 16 << 20) }
    }
}

// MARK: - App name + icon (manifest/arsc walk, as Husk's shell does)

enum LCAndroidApkDescribe {
    static func describe(apks: [String]) -> (label: String?, iconPNG: Data?) {
        for apk in apks {
            guard let zip = LCAndroidApkZip(path: apk),
                  let manifest = zip.entry(named: "AndroidManifest.xml", limit: 8 << 20),
                  let arsc = zip.entry(named: "resources.arsc", limit: 64 << 20) else { continue }
            let info = LCAndroidApkMetadata.read(manifest: manifest, resources: arsc)
            guard info.label != nil || info.iconEntry != nil else { continue }
            var icon: Data?
            if let iconEntry = info.iconEntry {
                if iconEntry.hasSuffix(".xml") {
                    icon = adaptiveIcon(zip: zip, xml: iconEntry, resources: arsc)?.pngData()
                } else if let data = zip.entry(named: iconEntry, limit: 16 << 20) {
                    // Stored as PNG whatever it was (webp included), so the
                    // grid needs no WebP handling.
                    icon = UIImage(data: data)?.pngData()
                }
            }
            if icon == nil, let raw = zip.heuristicIcon() {
                icon = UIImage(data: raw)?.pngData()
            }
            return (info.label, icon)
        }
        // No readable manifest/arsc in any APK: heuristic icon only.
        for apk in apks {
            if let zip = LCAndroidApkZip(path: apk), let raw = zip.heuristicIcon(),
               let png = UIImage(data: raw)?.pngData() {
                return (nil, png)
            }
        }
        return (nil, nil)
    }

    /// Adaptive icon composed like a launcher: background (bitmap or colour)
    /// under foreground on the 108-unit canvas, cut to the visible 72.
    /// Ported from Husk's TranslationLayer.adaptiveIcon.
    private static func adaptiveIcon(zip: LCAndroidApkZip, xml: String, resources: Data) -> UIImage? {
        guard let data = zip.entry(named: xml, limit: 4 << 20) else { return nil }
        let layers = LCAndroidApkMetadata.adaptiveLayers(data)
        func picture(_ id: UInt32?) -> UIImage? {
            guard let id, let path = LCAndroidApkMetadata.bitmap(for: id, resources: resources),
                  !path.hasSuffix(".xml"),
                  let bytes = zip.entry(named: path, limit: 16 << 20) else { return nil }
            return UIImage(data: bytes)
        }
        let fore = picture(layers.foreground)
        let back = picture(layers.background)
        var color = layers.backgroundColor
        if color == nil, back == nil, let id = layers.background {
            color = LCAndroidApkMetadata.color(for: id, resources: resources)
        }
        guard fore != nil || back != nil else { return nil }

        let side: CGFloat = 432
        let visible = side * 72 / 108
        let format = UIGraphicsImageRendererFormat()
        format.scale = 1
        format.opaque = back != nil || color.map { $0 >> 24 == 0xFF } == true
        let renderer = UIGraphicsImageRenderer(size: CGSize(width: visible, height: visible),
                                               format: format)
        return renderer.image { ctx in
            let canvas = CGRect(x: -(side - visible) / 2, y: -(side - visible) / 2,
                                width: side, height: side)
            if let color {
                UIColor(red: CGFloat((color >> 16) & 0xFF) / 255,
                        green: CGFloat((color >> 8) & 0xFF) / 255,
                        blue: CGFloat(color & 0xFF) / 255,
                        alpha: CGFloat(color >> 24) / 255).setFill()
                ctx.fill(CGRect(x: 0, y: 0, width: visible, height: visible))
            } else if back == nil {
                UIColor.white.setFill()
                ctx.fill(CGRect(x: 0, y: 0, width: visible, height: visible))
            }
            back?.draw(in: canvas)
            fore?.draw(in: canvas)
        }
    }
}

// MARK: - Session / crash log persistence

/// The engine runs in-process, so a hard crash kills LiveContainer and the
/// in-memory attempt log with it. Snapshot it to disk while running; a
/// leftover "running" marker at next launch means the last session died,
/// and its snapshot becomes crash.log for the long-press menu.
enum LCAndroidLog {
    static func sessionURL(_ app: LCAndroidApp) -> URL {
        app.dir.appendingPathComponent("session.log")
    }
    static func crashURL(_ app: LCAndroidApp) -> URL {
        app.dir.appendingPathComponent("crash.log")
    }
    private static func markerURL(_ dir: URL) -> URL {
        dir.appendingPathComponent("session.running")
    }
    static func hasCrashLog(_ app: LCAndroidApp) -> Bool {
        FileManager.default.fileExists(atPath: crashURL(app).path)
    }
    static func crashText(_ app: LCAndroidApp) -> String {
        (try? String(contentsOf: crashURL(app), encoding: .utf8)) ?? "(无日志)"
    }

    static func beginSession(_ app: LCAndroidApp) {
        let stamp = ISO8601DateFormatter().string(from: Date())
        try? stamp.write(to: markerURL(app.dir), atomically: true, encoding: .utf8)
        snapshot(app, state: LCAndroidEngine.state)
    }

    static func snapshot(_ app: LCAndroidApp, state: Int32) {
        let log = LCAndroidEngine.attemptLog
        let tail = log.count > 200_000 ? String(log.suffix(200_000)) : log
        let text = "app=\(app.displayLabel) package=\(app.packageName) "
            + "state=\(state) time=\(ISO8601DateFormatter().string(from: Date()))\n" + tail
        try? text.write(to: sessionURL(app), atomically: true, encoding: .utf8)
    }

    /// clean=false: engine reported failed/ended. Either way the marker goes,
    /// so only a process death leaves one behind.
    static func finishSession(_ app: LCAndroidApp, clean: Bool) {
        snapshot(app, state: LCAndroidEngine.state)
        let fm = FileManager.default
        if !clean {
            try? fm.removeItem(at: crashURL(app))
            try? fm.copyItem(at: sessionURL(app), to: crashURL(app))
        }
        try? fm.removeItem(at: markerURL(app.dir))
    }

    static func recoverCrashedSessions(root: URL) {
        let fm = FileManager.default
        let dirs = (try? fm.contentsOfDirectory(at: root, includingPropertiesForKeys: nil)) ?? []
        for dir in dirs where fm.fileExists(atPath: markerURL(dir).path) {
            let session = dir.appendingPathComponent("session.log")
            let crash = dir.appendingPathComponent("crash.log")
            if fm.fileExists(atPath: session.path) {
                try? fm.removeItem(at: crash)
                try? fm.copyItem(at: session, to: crash)
            }
            try? fm.removeItem(at: markerURL(dir))
        }
    }
}
