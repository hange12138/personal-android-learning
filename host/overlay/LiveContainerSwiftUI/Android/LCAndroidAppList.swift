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
        for dir in [-1.0, 1.0] {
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
        for dir in [-1.0, 1.0] {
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
        let badgeSize = min(21, max(15, round(side * 0.33)))
        badge.frame = CGRect(x: icon.frame.maxX - badgeSize + 4, y: icon.frame.minY - 4,
                             width: badgeSize, height: badgeSize)
    }

    func configure(_ app: LCAndroidApp) {
        name.text = app.label
        accessibilityLabel = app.label
        accessibilityValue = "Android"
        if let image = app.iconImage {
            icon.image = image
            icon.backgroundColor = .secondarySystemBackground
            fallback.text = nil
        } else {
            icon.image = nil
            icon.backgroundColor = UIColor(red: 0.24, green: 0.72, blue: 0.35, alpha: 1)
            fallback.text = String(app.label.prefix(1)).uppercased()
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
                }
                self.refresh()
            }
        }
        LCAndroidPickerDelegate.retained = delegate
        picker.delegate = delegate
        present(picker, animated: true)
    }

    /// "+" menu entry: JIT-less toggle + certificate status (was the tab).
    func showAndroidSettings() {
        let jitless = LCAndroidEngine.jitlessEnabled
        let cert = LCAndroidEngine.hasCertificate
        let alert = UIAlertController(
            title: "安卓设置",
            message: LCAndroidEngine.isEmbedded
                ? (jitless && !cert
                   ? "未导入签名证书：先在「设置」里导入证书，免 JIT 才能转换应用库；否则启动需要 JIT。"
                   : "引擎已内嵌。免 JIT \(jitless ? "开" : "关")，证书\(cert ? "已导入" : "未导入")。")
                : "未找到内嵌的 AndroidEngine.framework，请用改造版 IPA 安装。",
            preferredStyle: .actionSheet)
        alert.addAction(UIAlertAction(
            title: jitless ? "关闭免 JIT 启动" : "开启免 JIT 启动", style: .default) { _ in
            LCAndroidEngine.jitlessEnabled.toggle()
        })
        alert.addAction(UIAlertAction(title: "好", style: .cancel))
        alert.popoverPresentationController?.barButtonItem = navigationItem.leftBarButtonItems?.first
        present(alert, animated: true)
    }

    func launchAndroid(_ app: LCAndroidApp) {
        navigationItem.searchController?.searchBar.resignFirstResponder()
        if LCAndroidEngine.state != 0, LCAndroidEngine.loadedApk != app.baseApk {
            showAndroidError("引擎已启动过其他应用，请杀掉 LiveContainer 重新打开后再启动。")
            return
        }
        let host = UIHostingController(rootView: LCAndroidLaunchView(app: app) { [weak self] in
            self?.dismiss(animated: true)
        })
        host.modalPresentationStyle = .fullScreen
        present(host, animated: true)
    }

    func menuAndroid(for app: LCAndroidApp) -> UIMenu {
        UIMenu(title: "\(app.label)\n\(app.packageName)", children: [
            UIAction(title: "打开", image: UIImage(systemName: "play.fill")) { [weak self] _ in
                self?.launchAndroid(app)
            },
            UIAction(title: "删除", image: UIImage(systemName: "trash"),
                     attributes: .destructive) { [weak self] _ in
                guard let self else { return }
                let alert = UIAlertController(
                    title: "删除「\(app.label)」？",
                    message: "应用和它的数据都会被删除。",
                    preferredStyle: .alert)
                alert.addAction(UIAlertAction(title: "删除", style: .destructive) { _ in
                    LCAndroidStore.shared.delete(app)
                    self.refresh()
                })
                alert.addAction(UIAlertAction(title: "取消", style: .cancel))
                self.present(alert, animated: true)
            },
        ])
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
                    Text("免 JIT 准备失败").font(.headline).foregroundStyle(.white)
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
                try await LCAndroidEngine.prepareJITLess(apks: app.allApks) { text in
                    Task { @MainActor in preparing = text }
                }
                preparing = nil
            } catch {
                preparing = nil
                self.error = error.localizedDescription
            }
        }
    }
}
