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
    var id: String { packageName }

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

    nonisolated static var root: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("AndroidApps", isDirectory: true)
    }
    nonisolated static var sharedStorage: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("AndroidShared", isDirectory: true)
    }

    private init() { reload() }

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
            }
            return app
        }.sorted { $0.label.localizedCaseInsensitiveCompare($1.label) == .orderedAscending }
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
            // Launcher icon (best-effort; cell falls back to a letter tile).
            if let icon = LCAndroidApkIcon.extract(fromApk: baseDest.path) {
                try? icon.write(to: dir.appendingPathComponent("icon.png"))
            }
            // Metadata from the engine scanner.
            let apks = [baseDest.path] + (0..<splitIndex).map {
                dir.appendingPathComponent("split-\($0 + 1).apk").path
            }
            let report = LCAndroidEngine.scan(apks: apks)
            let meta: [String: Any] = [
                "label": (report["label"] as? String) ?? package,
                "engine": (report["engine"] as? String) ?? "Java",
                "orientation": Int(LCAndroidEngine.orientation(apk: baseDest.path)),
                "report": report,
            ]
            if let data = try? JSONSerialization.data(withJSONObject: meta, options: [.prettyPrinted]) {
                try? data.write(to: dir.appendingPathComponent("meta.json"))
            }
            reload()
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

// MARK: - Launcher icon extraction (minimal ZIP reader; APKs are ZIPs)

/// Picks the largest launcher bitmap in the APK. Adaptive-icon XML and
/// vector drawables are skipped — those apps get the letter-tile fallback
/// until ApkMetadata (Husk's resources.arsc walk) is ported.
enum LCAndroidApkIcon {
    static func extract(fromApk path: String) -> Data? {
        guard let data = try? Data(contentsOf: URL(fileURLWithPath: path), options: .mappedIfSafe),
              data.count > 22 else { return nil }
        func u16(_ o: Int) -> Int { Int(data[o]) | Int(data[o + 1]) << 8 }
        func u32(_ o: Int) -> Int { u16(o) | u16(o + 2) << 16 }
        // End of central directory: scan back over the optional comment.
        var eocd = -1
        for o in stride(from: data.count - 22, through: max(0, data.count - 22 - 65536), by: -1)
        where u32(o) == 0x06054b50 { eocd = o; break }
        guard eocd >= 0 else { return nil }
        var best: (score: Int, size: Int, offset: Int, method: Int, compressed: Int, raw: Int)?
        var o = u32(eocd + 16) // central directory offset
        for _ in 0..<u16(eocd + 10) {
            guard o + 46 <= data.count, u32(o) == 0x02014b50 else { break }
            let method = u16(o + 10), compressed = u32(o + 20), raw = u32(o + 24)
            let nameLen = u16(o + 28), extraLen = u16(o + 30), commentLen = u16(o + 32)
            let local = u32(o + 42)
            let name = String(bytes: data[(o + 46)..<(o + 46 + nameLen)], encoding: .utf8) ?? ""
            o += 46 + nameLen + extraLen + commentLen
            let lower = name.lowercased()
            guard lower.hasSuffix(".png") || lower.hasSuffix(".webp"),
                  lower.contains("launcher") || lower.contains("icon"),
                  raw > 0, raw < 4_000_000 else { continue }
            var score = raw
            if lower.contains("mipmap") { score += 10_000_000 }
            if lower.contains("xxxhdpi") { score += 3_000_000 }
            else if lower.contains("xxhdpi") { score += 2_000_000 }
            else if lower.contains("xhdpi") { score += 1_000_000 }
            if lower.contains("round") { score += 500_000 }
            if best == nil || score > best!.score {
                best = (score, raw, local, method, compressed, raw)
            }
        }
        guard let best, best.offset + 30 <= data.count,
              u32(best.offset) == 0x04034b50 else { return nil }
        let start = best.offset + 30 + u16(best.offset + 26) + u16(best.offset + 28)
        guard start + best.compressed <= data.count else { return nil }
        let payload = data[start..<(start + best.compressed)]
        switch best.method {
        case 0: return Data(payload)
        case 8: // raw DEFLATE
            var out = [UInt8](repeating: 0, count: best.raw)
            let written = payload.withUnsafeBytes { src in
                compression_decode_buffer(&out, best.raw,
                                          src.bindMemory(to: UInt8.self).baseAddress!,
                                          best.compressed, nil, COMPRESSION_ZLIB)
            }
            return written == best.raw ? Data(out) : nil
        default: return nil
        }
    }
}
