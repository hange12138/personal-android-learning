// LCAndroidStore.swift — imported APKs under Documents/AndroidApps/<package>/
import Foundation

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
}

@MainActor
final class LCAndroidStore: ObservableObject {
    static let shared = LCAndroidStore()
    @Published var apps: [LCAndroidApp] = []
    @Published var busy: String?
    @Published var lastError: String?

    static var root: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("AndroidApps", isDirectory: true)
    }
    static var sharedStorage: URL {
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
