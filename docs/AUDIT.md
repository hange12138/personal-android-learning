# 审计记录（2026-12-28）

环境：iPhone iOS 27.3.1，免费 Apple ID 自签（AltStore 等）；Intel Mac / macOS 26 / Xcode 已装。
目标：只做 Husk 翻译层，主要运行影视类 APK，免 JIT 启动优先，自用自签。

## Husk
- 源码完整，GPL-2.0-or-later。翻译层在 `src/translation-layer/` + `src/translation-layer-next/`，Java framework 在 `src/java-framework/`，App 壳在 `src/app/Husk/`。
- 影视相关能力已存在：`android.media.MediaCodec` 的 H.264/HEVC 走 VideoToolbox 硬解，AAC/MP3 走 AudioToolbox（`husk-tl-dvm-media.c`、`MediaCodecList.java`）；有 WebView 实现。未见 Widevine/DRM 实现——带 DRM 的正版影视 App 大概率播不了，无 DRM 的（多数第三方影视 APK、ExoPlayer + HLS/MP4）是目标。
- 免 JIT 已实现（`JITLess.swift`）：首次启动前把 APK 的 .so 转成 Mach-O dylib 并用用户开发者证书签名，之后 iOS 直接映射执行，不需要调试器/JIT。需要导入签名证书（.p12）；免费 ID 证书 7 天过期，续签后已转换库可能要重签（签名标签含证书与 bundle ID）。
- 构建注意：`ci_build.sh` 会连 QEMU 一起编；Java runtime 资源（`build/java-runtime`，含 ART APEX 的 jar/.so、ICU、framework-res）不在仓库里，需从 Lineage 镜像提取（`build_java_runtime.sh` 默认路径是作者本机目录）。第一步先在 Mac 上验证能否产出只含翻译层的构建，缺失资源从官方 Husk IPA/Lineage 镜像补齐（自用阶段）。
- 目标架构 arm64，Intel Mac 交叉编译 iOS arm64 没问题；慢在 ANGLE/QEMU 等依赖编译，砍掉 QEMU 后大幅减少。

## LiveContainer
- AddOns 机制存在（`AddOns/LCSourceManagerAddOn`，constructor 注册 tab/URL handler），可作安卓模块的 UI 入口参考。
- TweakLoader 支持 .framework；LiveProcess 为独立辅助进程，适合承载引擎。
- 宿主改造点：LCAppModel/LCAppListView 增加 android 类型、APK 导入、模块管理、权限说明与 entitlements（免费 ID 下内存权限开不了，走兼容模式）。

## 风险
- 影视 App 常见加固、32 位 .so、Google 服务、DRM、WebView 内核差异，都可能导致单个 App 跑不起来；以具体目标 APK 实测为准。
- iOS 27.3.1 + 免费 ID：3 个 App 上限、7 天续签；LiveContainer 本体占 1 个名额，引擎模块在容器内不额外占用。
