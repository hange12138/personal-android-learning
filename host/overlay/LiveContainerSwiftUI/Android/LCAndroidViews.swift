// LCAndroidViews.swift — full-screen Java-app screen (trimmed port of
// Husk's TLUnityView .java branch). The app list lives in LiveContainer's
// own Apps grid; see LCAndroidAppList.swift.
import SwiftUI
import UIKit
import Darwin
import QuartzCore
import AVFoundation

// MARK: - Running screen

struct LCAndroidScreenView: View {
    let app: LCAndroidApp
    var onClose: () -> Void
    @State private var status = "启动中…"
    @State private var showLog = false
    @State private var logText = ""
    @State private var sessionFinished = false

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()
            LCAndroidMetalView(app: app)
                .ignoresSafeArea()
            VStack {
                HStack {
                    Button("退出") { confirmExit() }
                        .padding(.horizontal, 12).padding(.vertical, 6)
                        .background(.black.opacity(0.5), in: Capsule()).foregroundStyle(.white)
                    Spacer()
                    Text(status).font(.caption).foregroundStyle(.white)
                        .padding(.horizontal, 10).padding(.vertical, 6)
                        .background(.black.opacity(0.5), in: Capsule())
                    Button(showLog ? "隐藏日志" : "日志") {
                        logText = LCAndroidEngine.attemptLog; showLog.toggle()
                    }
                    .padding(.horizontal, 12).padding(.vertical, 6)
                    .background(.black.opacity(0.5), in: Capsule()).foregroundStyle(.white)
                }
                .padding(.horizontal, 12)
                Spacer()
                if showLog {
                    ScrollView {
                        Text(logText.isEmpty ? "(空)" : logText)
                            .font(.system(size: 10, design: .monospaced))
                            .foregroundStyle(.green).frame(maxWidth: .infinity, alignment: .leading)
                    }
                    .frame(height: 220).background(.black.opacity(0.85))
                }
            }
        }
        .task {
            // Persist the attempt log as we go: a hard crash takes the whole
            // process (and the in-memory log) with it, so the last snapshot
            // on disk is what survives for the crash-log menu entry.
            LCAndroidLog.beginSession(app)
            var tick = 0
            while !Task.isCancelled {
                let state = LCAndroidEngine.state
                switch state {
                case 1: status = "加载中…"
                case 2:
                    if tick % 2 == 0 {
                        let fps = LCAndroidEngine.perfFps
                        status = fps > 0 ? String(format: "运行中 · %.0f fps", fps) : "运行中"
                    }
                case 3: status = "启动失败，长按图标看崩溃日志"
                case 4: status = "应用已退出"
                default: status = "启动中…"
                }
                if (state == 3 || state == 4), !sessionFinished {
                    sessionFinished = true
                    LCAndroidLog.finishSession(app, clean: state == 4)
                }
                tick += 1
                if tick % 8 == 0, !sessionFinished {
                    LCAndroidLog.snapshot(app, state: state)
                }
                if showLog { logText = LCAndroidEngine.attemptLog }
                try? await Task.sleep(nanoseconds: 500_000_000)
            }
        }
    }

    private func confirmExit() {
        if !sessionFinished {
            sessionFinished = true
            LCAndroidLog.finishSession(app, clean: true)
        }
        // Unload the engine session (not just pause): the render surface is
        // bound to this view's layer, so a later launch into a new view
        // would draw into the dead layer and stay black until LC restarts.
        status = "正在退出…"
        Task {
            await LCAndroidEngine.unload()
            onClose()
        }
    }
}

struct LCAndroidMetalView: UIViewRepresentable {
    let app: LCAndroidApp
    func makeUIView(context: Context) -> LCAndroidUIView { LCAndroidUIView(app: app) }
    func updateUIView(_ view: LCAndroidUIView, context: Context) {}
}

final class LCAndroidUIView: UIView, UIKeyInput {
    override class var layerClass: AnyClass { CAMetalLayer.self }
    private let app: LCAndroidApp
    private var launched = false
    private var webHost: UIView?
    private var pointers: [ObjectIdentifier: Int32] = [:]
    private static weak var current: LCAndroidUIView?

    init(app: LCAndroidApp) {
        self.app = app
        super.init(frame: .zero)
        backgroundColor = .black
        isMultipleTouchEnabled = true
        contentScaleFactor = LCAndroidEngine.renderScale
        if let metal = layer as? CAMetalLayer {
            metal.pixelFormat = .bgra8Unorm
            metal.framebufferOnly = true
            metal.contentsScale = LCAndroidEngine.renderScale
            metal.isOpaque = true
        }
        Self.current = self
        installHostCallbacks()
        let back = UIScreenEdgePanGestureRecognizer(target: self, action: #selector(edgeSwiped(_:)))
        back.edges = .left
        addGestureRecognizer(back)
        for name in [UIResponder.keyboardWillChangeFrameNotification,
                     UIResponder.keyboardWillHideNotification] {
            NotificationCenter.default.addObserver(self, selector: #selector(keyboardMoved(_:)),
                                                   name: name, object: nil)
        }
        NotificationCenter.default.addObserver(forName: UIApplication.willResignActiveNotification,
                                               object: nil, queue: .main) { _ in
            LCAndroidEngine.setPaused(true)
        }
        NotificationCenter.default.addObserver(forName: UIApplication.didBecomeActiveNotification,
                                               object: nil, queue: .main) { [weak self] _ in
            if self?.window != nil { LCAndroidEngine.setPaused(false) }
        }
    }
    required init?(coder: NSCoder) { fatalError("not used") }
    deinit { NotificationCenter.default.removeObserver(self) }

    override func hitTest(_ point: CGPoint, with event: UIEvent?) -> UIView? {
        if LCAndroidEngine.webHit(x: Float(point.x), y: Float(point.y)) { return nil }
        return super.hitTest(point, with: event)
    }

    @objc private func edgeSwiped(_ g: UIScreenEdgePanGestureRecognizer) {
        if g.state == .ended, g.translation(in: self).x > 60 { LCAndroidEngine.back() }
    }

    @objc private func keyboardMoved(_ note: Notification) {
        guard let window, let end = note.userInfo?[UIResponder.keyboardFrameEndUserInfoKey] as? CGRect
        else { return }
        let hiding = note.name == UIResponder.keyboardWillHideNotification
        let mine = convert(bounds, to: window)
        let covered = hiding ? 0 : max(0, mine.maxY - window.convert(end, from: nil).minY)
        let k = contentScaleFactor, inset = window.safeAreaInsets
        LCAndroidEngine.setInsets(left: Int32(inset.left * k), top: Int32(inset.top * k),
                                  right: Int32(inset.right * k), bottom: Int32(inset.bottom * k),
                                  keyboard: Int32((covered * k).rounded()))
        if hiding, !isFirstResponder { LCAndroidEngine.keyboardClosed() }
    }

    private func installHostCallbacks() {
        LCAndroidEngine.setHost(
            keyboard: { show, inputType, _ in
                DispatchQueue.main.async {
                    guard let view = LCAndroidUIView.current else { return }
                    if show == 0 { view.resignFirstResponder(); return }
                    let cls = inputType & 0xF, variation = inputType & 0xFF0
                    switch cls {
                    case 2: view.keyboardType = variation == 0x10 ? .numberPad : .decimalPad
                    case 3: view.keyboardType = .phonePad
                    case 4: view.keyboardType = .numbersAndPunctuation
                    default: view.keyboardType = variation == 0x20 ? .emailAddress : .default
                    }
                    view.isSecureTextEntry = (cls == 1 && (variation == 0x80 || variation == 0xE0))
                    view.returnKeyType = .done
                    view.becomeFirstResponder()
                }
            },
            setClipboard: { text in
                guard let text else { return }
                let s = String(cString: text)
                DispatchQueue.main.async { UIPasteboard.general.string = s }
            },
            getClipboard: {
                guard let s = UIPasteboard.general.string else { return nil }
                return strdup(s)
            },
            share: { text in
                guard let text else { return }
                let s = String(cString: text)
                DispatchQueue.main.async {
                    guard let view = LCAndroidUIView.current,
                          let root = view.window?.rootViewController else { return }
                    root.present(UIActivityViewController(activityItems: [s], applicationActivities: nil),
                                 animated: true)
                }
            },
            orientation: { _ in })
    }

    private func attachWebHost() {
        guard let superview, webHost == nil else { return }
        let host = UIView(frame: frame)
        host.backgroundColor = .black
        superview.insertSubview(host, belowSubview: self)
        let back = UIScreenEdgePanGestureRecognizer(target: self, action: #selector(edgeSwiped(_:)))
        back.edges = .left
        host.addGestureRecognizer(back)
        webHost = host
        LCAndroidEngine.webAttach(screen: self, container: host,
                                  scale: Float(contentScaleFactor), fresh: LCAndroidEngine.state == 0)
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        if let webHost, webHost.frame != frame { webHost.frame = frame }
        guard bounds.width > 0, bounds.height > 0 else { return }
        let w = Int((bounds.width * contentScaleFactor).rounded())
        let h = Int((bounds.height * contentScaleFactor).rounded())
        (layer as? CAMetalLayer)?.drawableSize = CGSize(width: w, height: h)
        guard !launched, window != nil else { return }
        // Wait for the orientation the app asks for (portrait film apps).
        let portrait = LCAndroidEngine.orientation(apk: app.baseApk) != 0
        if portrait && h <= w { return }
        launched = true
        let session = AVAudioSession.sharedInstance()
        try? session.setCategory(.playback, mode: .default, options: [.mixWithOthers])
        try? session.setActive(true)
        attachWebHost()
        if let inset = window?.safeAreaInsets {
            let k = contentScaleFactor
            LCAndroidEngine.setInsets(left: Int32(inset.left * k), top: Int32(inset.top * k),
                                      right: Int32(inset.right * k), bottom: Int32(inset.bottom * k),
                                      keyboard: 0)
        }
        if LCAndroidEngine.state == 0 {
            _ = LCAndroidEngine.launchJava(
                apk: app.baseApk, splits: app.splits, dataDir: app.dataDir,
                layer: layer, width: w, height: h, density: Float(contentScaleFactor),
                sharedStorage: LCAndroidStore.sharedStorage.path)
        }
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        if window != nil { LCAndroidEngine.setPaused(false); setNeedsLayout() }
        else { LCAndroidEngine.setPaused(true); if isFirstResponder { resignFirstResponder() } }
    }

    // MARK: touch
    private func id(for touch: UITouch) -> Int32 {
        let key = ObjectIdentifier(touch)
        if let existing = pointers[key] { return existing }
        var next: Int32 = 0
        while pointers.values.contains(next) { next += 1 }
        pointers[key] = next
        return next
    }
    private func send(_ touches: Set<UITouch>, phase: Int32) {
        for t in touches {
            let p = t.location(in: self)
            LCAndroidEngine.touch(phase: phase, id: id(for: t),
                                  x: Float(p.x * contentScaleFactor),
                                  y: Float(p.y * contentScaleFactor))
            if phase == 2 || phase == 3 { pointers[ObjectIdentifier(t)] = nil }
        }
    }
    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) { send(touches, phase: 0) }
    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        // Forward every coalesced sample: at 120 Hz touch sampling, sending
        // only the latest point per event makes scrolling step at the
        // event rate instead of tracking the finger.
        for t in touches {
            let samples = event?.coalescedTouches(for: t) ?? [t]
            for sample in samples {
                let p = sample.location(in: self)
                LCAndroidEngine.touch(phase: 1, id: id(for: t),
                                      x: Float(p.x * contentScaleFactor),
                                      y: Float(p.y * contentScaleFactor))
            }
        }
    }
    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) { send(touches, phase: 2) }
    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        send(touches, phase: 3); pointers.removeAll()
    }

    // MARK: keyboard
    override var canBecomeFirstResponder: Bool { true }
    var hasText: Bool { true }
    var autocorrectionType: UITextAutocorrectionType = .no
    var autocapitalizationType: UITextAutocapitalizationType = .none
    var spellCheckingType: UITextSpellCheckingType = .no
    var smartQuotesType: UITextSmartQuotesType = .no
    var smartDashesType: UITextSmartDashesType = .no
    var smartInsertDeleteType: UITextSmartInsertDeleteType = .no
    var keyboardType: UIKeyboardType = .default
    var isSecureTextEntry = false
    var returnKeyType: UIReturnKeyType = .done

    func insertText(_ text: String) {
        if text == "\n" { LCAndroidEngine.textAction() } else { LCAndroidEngine.insertText(text) }
    }
    func deleteBackward() { LCAndroidEngine.deleteBackward() }
}
