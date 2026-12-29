// LCAndroidAppList.swift — Android apps inside LiveContainer's Apps grid:
// grid cell with a robot badge (top-right of the icon), the "+" menu's
// "install via APK" entry, tap-to-launch and the long-press menu.
// Wired in by host/patches/0001-android-apps-in-app-list.patch.
import SwiftUI
import UIKit
import UniformTypeIdentifiers

// MARK: - Robot badge (simple self-drawn robot head, no trademark artwork)

final class LCAndroidRobotBadge: UIView {
    override init(frame: CGRect) {
        super.init(frame: frame)
        backgroundColor = UIColor(red: 0.24, green: 0.72, blue: 0.35, alpha: 1) // android-ish green
        clipsToBounds = true
        layer.borderWidth = 1
        isUserInteractionEnabled = false
        accessibilityLabel = "Android"
    }
    required init?(coder: NSCoder) { fatalError("not used") }

    override func layoutSubviews() {
        super.layoutSubviews()
        layer.cornerRadius = bounds.width / 2
        layer.borderColor = UIColor.systemBackground.resolvedColor(with: traitCollection).cgColor
        setNeedsDisplay()
    }

    override func draw(_ rect: CGRect) {
        guard let ctx = UIGraphicsGetCurrentContext() else { return }
        let s = min(rect.width, rect.height)
        let cx = rect.midX, cy = rect.midY
        ctx.setStrokeColor(UIColor.white.cgColor)
        ctx.setFillColor(UIColor.white.cgColor)
        ctx.setLineWidth(max(1, s * 0.07))
        ctx.setLineCap(.round)
        // Antennae
        for dir in [CGFloat(-1), CGFloat(1)] {
            ctx.move(to: CGPoint(x: cx + dir * s * 0.16, y: cy - s * 0.22))
            ctx.addLine(to: CGPoint(x: cx + dir * s * 0.30, y: cy - s * 0.38))
            ctx.strokePath()
        }
        // Head: flat-bottomed dome
        let head = UIBezierPath()
        let hw = s * 0.34, top = cy - s * 0.24, bottom = cy + s * 0.26
        head.move(to: CGPoint(x: cx - hw, y: bottom))
        head.addLine(to: CGPoint(x: cx - hw, y: cy - s * 0.02))
        head.addQuadCurve(to: CGPoint(x: cx + hw, y: cy - s * 0.02),
                          controlPoint: CGPoint(x: cx, y: top - s * 0.22))
        head.addLine(to: CGPoint(x: cx + hw, y: bottom))
        head.close()
        head.fill()
        // Eyes (punched out in badge green)
        ctx.setFillColor(backgroundColor!.cgColor)
        let eye = s * 0.055
        for dir in [CGFloat(-1), CGFloat(1)] {
            ctx.fillEllipse(in: CGRect(x: cx + dir * s * 0.16 - eye, y: cy - s * 0.06 - eye,
                                       width: eye * 2, height: eye * 2))
        }
    }
}

// MARK: - Grid cell (mirrors LCAppIconCell metrics)

final class LCAndroidIconCell: UICollectionViewCell {
    private let icon = UIImageView()
    private let fallback = UILabel()
    private let name = UILabel()
    private let badge = LCAndroidRobotBadge()

    override init(frame: CGRect) {
        super.init(frame: frame)
        isAccessibilityElement = true
        accessibilityTraits = .button
        icon.contentMode = .scaleAspectFit
        icon.clipsToBounds = true
        icon.layer.cornerCurve = .continuous
        icon.backgroundColor = .secondarySystemBackground
        contentView.addSubview(icon)
        fallback.textAlignment = .center
        fallback.textColor = .white
        fallback.font = .boldSystemFont(ofSize: 24)
        icon.addSubview(fallback)
        name.textAlignment = .center
        name.adjustsFontSizeToFitWidth = true
        name.minimumScaleFactor = 0.85
        name.lineBreakMode = .byTruncatingTail
        contentView.addSubview(name)
        contentView.addSubview(badge) // above icon, top-right corner
    }
    required init?(coder: NSCoder) { fatalError("not used") }

    override func prepareForReuse() {
        super.prepareForReuse()
        icon.image = nil
        fallback.text = nil
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        // Same icon frame as LCAppIconCell (iconFrame in LCAppIconCell.swift).
        let side = max(1, bounds.height - LCAppGridLayout.captionAndSpacing)
        icon.frame = CGRect(x: floor((bounds.width - side) / 2), y: 8, width: side, height: side)
        icon.layer.cornerRadius = side * 0.225
        fallback.frame = icon.bounds
        name.font = .systemFont(ofSize: bounds.width < 68 ? 11 : 13)
        name.frame = CGRect(x: 1, y: icon.frame.maxY + 5, width: bounds.width - 2, height: 18)
        // Inside the icon's top-right corner, clear of the rounded corner.
        let badgeSize = min(18, max(13, round(side * 0.28)))
        badge.frame = CGRect(x: icon.frame.maxX - badgeSize - 3, y: icon.frame.minY + 3,
                             width: badgeSize, height: badgeSize)
    }

    func configure(_ app: LCAndroidApp) {
        name.text = app.needs32Plugin ? app.displayLabel + " ·32位" : app.displayLabel
        accessibilityLabel = app.displayLabel
        accessibilityValue = app.needs32Plugin ? "Android 32位" : "Android"
        if let image = app.iconImage {
            icon.image = image
            icon.backgroundColor = .secondarySystemBackground
            fallback.text = nil
        } else {
            icon.image = nil
            icon.backgroundColor = UIColor(red: 0.24, green: 0.72, blue: 0.35, alpha: 1)
            fallback.text = String(app.displayLabel.prefix(1)).uppercased()
        }
        setNeedsLayout()
    }

    override var isHighlighted: Bool {
        didSet { icon.alpha = isHighlighted ? 0.65 : 1 }
    }

    var previewPath: UIBezierPath {
        UIBezierPath(roundedRect: icon.frame, cornerRadius: icon.layer.cornerRadius)
    }
}

// MARK: - Apps-page integration (called from the upstream patch)

extension LCAppListViewController {
    /// "+" menu entry: pick APK file(s) and import them into the grid.
    func chooseAPK() {
        LCAndroidPlugin.migrateLegacyIfNeeded()
        if LCAndroidPlugin.isDisabled {
            showAndroidError("引擎插件未启用：到「设置 → 插件管理」打开 AndroidEngine 的开关，并重启 LiveContainer。")
            return
        }
        guard LCAndroidPlugin.isEnabled else {
            showAndroidError("还没导入引擎插件：点 + → 安卓设置 → 导入引擎插件，先装 AndroidEngine.framework.zip 再装 APK。")
            return
        }
        let picker = UIDocumentPickerViewController(
            forOpeningContentTypes: [UTType(filenameExtension: "apk") ?? .data], asCopy: true)
        picker.allowsMultipleSelection = true
        let delegate = LCAndroidPickerDelegate { [weak self] urls in
            guard let self, !urls.isEmpty else { return }
            Task { @MainActor in
                await LCAndroidStore.shared.importApks(urls)
                if let error = LCAndroidStore.shared.lastError {
                    self.showAndroidError(error)
                    LCAndroidStore.shared.lastError = nil
                } else if let notice = LCAndroidStore.shared.lastNotice {
                    self.showAndroidInfo(notice)
                    LCAndroidStore.shared.lastNotice = nil
                }
                self.refresh()
            }
        }
        LCAndroidPickerDelegate.retained = delegate
        picker.delegate = delegate
        present(picker, animated: true)
    }

    /// "+" menu entry: plugin import/update. Day-to-day management (toggle,
    /// version, JIT-less, log) lives in Settings → Add-ons → AndroidEngine,
    /// registered by the plugin itself; this sheet is the bootstrap path
    /// for when no plugin is installed yet.
    func showAndroidSettings() {
        LCAndroidPlugin.migrateLegacyIfNeeded()
        let jitless = LCAndroidEngine.jitlessEnabled
        let cert = LCAndroidEngine.hasCertificate
        let installed = LCAndroidPlugin.isInstalled
        let message: String
        if LCAndroidPlugin.isDisabled {
            message = "引擎插件 \(LCAndroidPlugin.version ?? "") 已导入但未启用：到「设置 → 插件管理」打开 AndroidEngine 的开关，并重启 LiveContainer。"
        } else if installed {
            message = "引擎插件 \(LCAndroidPlugin.version ?? "") 已导入"
                + (LCAndroidPlugin.needsSigning ? "，证书已更新，需要重签。" : "。")
                + "开关/免 JIT/日志在「设置 → 插件管理 → AndroidEngine」。证书\(cert ? "已导入" : "未导入")。"
                + (jitless && !cert ? "未导入证书时免 JIT 无法转换应用库，启动需要 JIT。" : "")
        } else {
            message = "未导入引擎插件。导入 AndroidEngine.framework.zip 后才能安装和运行 APK。"
                + (cert ? "" : "另外还没导入签名证书，导入插件前请先在「设置」里导入。")
        }
        let plugin32 = LCAndroid32Plugin.discover()
        let message32 = plugin32 == nil
            ? "32 位插件未放入（32 位应用需要时将 Android32.framework 放入插件文件夹）。"
            : plugin32!.disabled ? "32 位插件已放入但未启用。"
            : "32 位插件已就绪\(plugin32!.version.map { " \($0)" } ?? "")。"
        let alert = UIAlertController(title: "安卓设置", message: message + message32,
                                      preferredStyle: .actionSheet)
        alert.addAction(UIAlertAction(
            title: installed ? "更新引擎插件…" : "导入引擎插件…", style: .default) { [weak self] _ in
            self?.chooseEnginePlugin()
        })
        if LCAndroidPlugin.isEnabled {
            alert.addAction(UIAlertAction(title: "重签引擎插件", style: .default) { [weak self] _ in
                self?.resignEnginePlugin()
            })
        }
        let curScale = LCAndroidEngine.renderScale
        let scaleTitle = curScale < 2 ? "画质：流畅（1.5x）→ 切到清晰（2x）"
            : curScale < 3 ? "画质：清晰（2x）→ 切到原生（3x，最耗性能）" : "画质：原生（3x）→ 切到流畅（1.5x）"
        alert.addAction(UIAlertAction(title: scaleTitle, style: .default) { _ in
            LCAndroidEngine.renderScale = curScale < 2 ? 2 : curScale < 3 ? 3 : 1.5
        })
        if installed {
            alert.addAction(UIAlertAction(title: "删除引擎插件", style: .destructive) { [weak self] _ in
                self?.deleteEnginePlugin()
            })
        }
        alert.addAction(UIAlertAction(title: "好", style: .cancel))
        alert.popoverPresentationController?.barButtonItem = navigationItem.leftBarButtonItems?.first
        present(alert, animated: true)
    }

    func chooseEnginePlugin() {
        let types: [UTType] = [.zip, .folder]
        let picker = UIDocumentPickerViewController(forOpeningContentTypes: types, asCopy: true)
        picker.allowsMultipleSelection = false
        let delegate = LCAndroidPickerDelegate { [weak self] urls in
            guard let self, let url = urls.first else { return }
            self.runPluginTask { progress in
                try await LCAndroidPlugin.importPlugin(from: url, progress: progress)
                return LCAndroidEngine.isLoaded
                    ? "引擎插件已更新，杀掉 LiveContainer 重新打开后生效。"
                    : "引擎插件 \(LCAndroidPlugin.version ?? "") 已导入并出现在「设置 → 插件管理」里，重启 LiveContainer 后插件自动加载；现在也可以直接通过 APK 安装应用。"
            }
        }
        LCAndroidPickerDelegate.retained = delegate
        picker.delegate = delegate
        present(picker, animated: true)
    }

    func resignEnginePlugin() {
        runPluginTask { progress in
            try await LCAndroidPlugin.sign(progress: progress)
            return "引擎插件已重签。"
        }
    }

    func deleteEnginePlugin() {
        let alert = UIAlertController(
            title: "删除引擎插件？",
            message: "已安装的安卓应用和数据会保留，重新导入插件后可继续使用。",
            preferredStyle: .alert)
        alert.addAction(UIAlertAction(title: "删除", style: .destructive) { [weak self] _ in
            do { try LCAndroidPlugin.delete() }
            catch { self?.showAndroidError(error.localizedDescription) }
        })
        alert.addAction(UIAlertAction(title: "取消", style: .cancel))
        present(alert, animated: true)
    }

    /// Run a plugin operation behind a progress alert, then show the result.
    func runPluginTask(_ work: @escaping (@escaping @Sendable (String) -> Void) async throws -> String) {
        let progressAlert = UIAlertController(title: "引擎插件", message: "正在处理…",
                                              preferredStyle: .alert)
        present(progressAlert, animated: true)
        Task { @MainActor in
            do {
                let result = try await work { text in
                    Task { @MainActor in progressAlert.message = text }
                }
                progressAlert.dismiss(animated: true) { [weak self] in
                    self?.showAndroidInfo(result)
                }
            } catch {
                progressAlert.dismiss(animated: true) { [weak self] in
                    self?.showAndroidError(error.localizedDescription)
                }
            }
        }
    }

    func showAndroidInfo(_ message: String) {
        let alert = UIAlertController(title: "完成", message: message, preferredStyle: .alert)
        alert.addAction(UIAlertAction(title: "好", style: .default))
        present(alert, animated: true)
    }

    func launchAndroid(_ app: LCAndroidApp) {
        navigationItem.searchController?.searchBar.resignFirstResponder()
        LCAndroidPlugin.migrateLegacyIfNeeded()
        if LCAndroidPlugin.isDisabled {
            showAndroidError("引擎插件未启用：到「设置 → 插件管理」打开 AndroidEngine 的开关，并重启 LiveContainer。")
            return
        }
        guard LCAndroidPlugin.isEnabled else {
            showAndroidError("未导入引擎插件：点 + → 安卓设置 → 导入引擎插件。")
            return
        }
        if app.needs32Plugin, !LCAndroid32Plugin.isEnabled {
            showAndroidError(LCAndroid32Plugin.isInstalled
                ? LCAndroid32Plugin.disabledMessage
                : LCAndroid32Plugin.missingMessage)
            return
        }
        let host = UIHostingController(rootView: LCAndroidLaunchView(app: app) { [weak self] in
            self?.dismiss(animated: true)
        })
        host.modalPresentationStyle = .fullScreen
        present(host, animated: true)
    }

    func menuAndroid(for app: LCAndroidApp) -> UIMenu {
        var children: [UIMenuElement] = [
            UIAction(title: "打开", image: UIImage(systemName: "play.fill")) { [weak self] _ in
                self?.launchAndroid(app)
            },
            UIAction(title: "删除", image: UIImage(systemName: "trash"),
                     attributes: .destructive) { [weak self] _ in
                guard let self else { return }
                let alert = UIAlertController(
                    title: "删除「\(app.displayLabel)」？",
                    message: "应用和它的数据都会被删除。",
                    preferredStyle: .alert)
                alert.addAction(UIAlertAction(title: "删除", style: .destructive) { _ in
                    LCAndroidStore.shared.delete(app)
                    self.refresh()
                })
                alert.addAction(UIAlertAction(title: "取消", style: .cancel))
                self.present(alert, animated: true)
            },
        ]
        if LCAndroidLog.hasCrashLog(app) {
            children.insert(UIAction(title: "查看崩溃日志",
                                     image: UIImage(systemName: "doc.text.magnifyingglass")) { [weak self] _ in
                guard let self else { return }
                let host = UIHostingController(rootView: LCAndroidLogView(
                    title: "\(app.displayLabel) 崩溃日志",
                    text: LCAndroidLog.crashText(app)) { [weak self] in
                    self?.dismiss(animated: true)
                })
                self.present(host, animated: true)
            }, at: 1)
        }
        return UIMenu(title: "\(app.displayLabel)\n\(app.packageName)", children: children)
    }

    func showAndroidError(_ message: String) {
        let alert = UIAlertController(title: "出错", message: message, preferredStyle: .alert)
        alert.addAction(UIAlertAction(title: "好", style: .default))
        present(alert, animated: true)
    }
}

private final class LCAndroidPickerDelegate: NSObject, UIDocumentPickerDelegate {
    static var retained: LCAndroidPickerDelegate?
    private let completion: ([URL]) -> Void
    init(_ completion: @escaping ([URL]) -> Void) { self.completion = completion }
    func documentPicker(_ controller: UIDocumentPickerViewController,
                        didPickDocumentsAt urls: [URL]) {
        completion(urls)
        Self.retained = nil
    }
    func documentPickerWasCancelled(_ controller: UIDocumentPickerViewController) {
        Self.retained = nil
    }
}

/// Prepare (JIT-less conversion) then show the running screen, full-screen.
struct LCAndroidLaunchView: View {
    let app: LCAndroidApp
    var onClose: () -> Void
    @State private var preparing: String? = "正在准备…"
    @State private var error: String?

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()
            if let error {
                VStack(spacing: 16) {
                    Text("启动准备失败").font(.headline).foregroundStyle(.white)
                    Text(error).font(.footnote).foregroundStyle(.white.opacity(0.8))
                        .multilineTextAlignment(.center)
                    Button("关闭") { onClose() }
                }.padding(24)
            } else if let preparing {
                VStack(spacing: 12) {
                    ProgressView().tint(.white)
                    Text(preparing).font(.footnote).foregroundStyle(.white)
                }
            } else {
                LCAndroidScreenView(app: app, onClose: onClose)
            }
        }
        .task {
            do {
                try await LCAndroidPlugin.ensureReady { text in
                    Task { @MainActor in preparing = text }
                }
                if app.needs32Plugin {
                    preparing = "正在加载 32 位插件…"
                    try LCAndroid32Plugin.ensureReady()
                }
                try await LCAndroidEngine.prepareJITLess(apks: app.allApks) { text in
                    Task { @MainActor in preparing = text }
                }
                // Clear any previous session (exited, failed, or another app):
                // launch only happens from idle, into this screen's layer.
                if LCAndroidEngine.state != 0 {
                    preparing = "正在关闭上一个应用…"
                    await LCAndroidEngine.unload()
                }
                preparing = nil
            } catch {
                preparing = nil
                self.error = error.localizedDescription
            }
        }
    }
}


/// Read-only log viewer with copy/share, for crash.log from the menu.
struct LCAndroidLogView: View {
    let title: String
    let text: String
    var onClose: () -> Void

    var body: some View {
        NavigationView {
            ScrollView {
                Text(text)
                    .font(.system(size: 11, design: .monospaced))
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .textSelection(.enabled)
                    .padding(12)
            }
            .navigationTitle(title)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("关闭") { onClose() }
                }
                ToolbarItem(placement: .primaryAction) {
                    Button("复制") { UIPasteboard.general.string = text }
                }
            }
        }
    }
}
