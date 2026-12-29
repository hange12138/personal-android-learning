# 宿主整合方案（最小可用版）

结论：**混合插件方式（用户 2026-12-29 定）。** 安卓引擎是 LC 的 UIAddOn 插件：用户在 + 菜单「安卓设置」里导入 `AndroidEngine.framework.zip`，LC 解压到 `Documents/Tweaks/UIAddOns/`、用已导入证书递归重签；此后 LC 启动时经 TweakLoader 把它加载进本体进程，出现在「设置 → 插件管理」里带开关（关 = 改名 `.disabled`，重启生效），点开是插件自注册的设置页（版本/引擎状态/免 JIT 开关/引擎日志）。本体只保留最小改造：App 列表 + 菜单「通过 APK 安装」/「安卓设置」（导入引导）、网格安卓应用混排 + 机器人角标、运行页与 store——官方插件接口不开放 App 列表注入，这部分只能在本体。免 JIT 复用 LC 证书。引擎更新只需导入新插件包，不用重装 IPA；后续优化重心在引擎。不走 LiveProcess（第二期）。

## 为什么这样选

- **UIAddOn 插件（用户要求）**：本体 IPA 保持小体积（约 3 MB 级），引擎 zip（57.1 MB）独立分发/更新，开关/设置页走 LC 官方插件管理，本体改造面收敛到 App 列表整合这一处 patch + overlay。代价是导入时必须已在 LC 里导入签名证书——我们用 `LCUtils.signAppBundle` 递归签插件 framework 及嵌套的 `libANGLE-shared.dylib`（注意 LC 自带 `signTweaks` 只签 framework 主二进制、不签嵌套 dylib，所以不能让用户用文件 App 手动丢文件夹，必须走 LC 内导入），签名 identifier 用 LC 的 bundle ID，library validation 才允许 TweakLoader/宿主 dlopen；免费 ID 证书 7 天轮换后插件需重签（已做：启动安卓应用前比对证书 tag，变了自动重签；也可手动「重签引擎插件」；但轮换后第一次冷启动 TweakLoader 可能先 dlopen 失败弹一次错，宿主重签后手动 dlopen 仍可启动，重启后恢复自动加载）。插件已加载后更新需重启 LC 生效。旧版 `Documents/AndroidEngine/` 位置首次使用自动迁移到 `Tweaks/UIAddOns/`。
- **主进程 vs LiveProcess**：引擎单进程只能跑一个应用、启动后不可复位（`husk_unity_state`/`husk_native_loaded_apk`，官方壳也是「关掉 Husk 才能换应用」）。LiveProcess 的 `customPayloadDylib` 入口虽存在，但要自己 bootstrap UIKit 并接 AppScene 的 scene presenter，是整块新工作。MVP 在主进程全屏呈现，退出安卓应用时走 LC 现成的「重开自身 + SIGKILL」重启（`LCSharedUtils.launchToGuestApp` 同款），状态干净、崩溃也只是 LC 重启。第二期再迁 LiveProcess 换崩溃隔离和多开。
- **零 pbxproj 改动 + 一个上游 patch**：LC 工程是文件系统同步组（`PBXFileSystemSynchronizedRootGroup`），把新源码丢进 `LiveContainerSwiftUI/Android/` 即自动入 target；引擎用 dlopen+dlsym 懒加载，不链接、不进 bridging header。UI 按用户要求融入 App 列表页而非单独 tab（原 tab 已移除，免 JIT 开关/证书状态并入 + 菜单「安卓设置」），这需要改上游两个文件，收敛为 `host/patches/0001-android-apps-in-app-list.patch`（+48/−9 行，CI 时 `git apply`，已对钉住 commit 验证可干净应用）：`LCAppListView.swift` 的 + 菜单加「通过 APK 安装」「安卓设置」、`refresh()` 混入安卓应用并计入总数/搜索；`LCAppGridView.swift` 网格第一节尾部追加安卓 cell（图标右上角自绘机器人角标）、点按启动、长按菜单（打开/删除）。安卓应用不进 `LCAppModel` 模型、不参与拖拽排序和隐藏区，排在 iOS 应用之后。

## 审计要点

### LiveContainer 侧

- 应用列表：启动时扫 `Documents/Applications/*.app` 建 `LCAppModel`（`LiveContainerSwiftUIApp.swift`）；导入 IPA 是解压 Payload→校验→移动→`patchExecAndSignIfNeed`（`LCAppListOperations.installIpaFile`）。安卓应用不进这套模型（独立目录、独立 store），只在网格数据源层拼到 iOS 应用之后，避免污染 iOS 应用的签名/容器逻辑。
- 启动：classic 模式写 `selected` 后重启自身、bootstrap 里 dlopen 客体应用；multitask 模式经 `AppSceneViewController` 用 NSExtension 拉起 LiveProcess 并呈现其 scene。MVP 借前者的重启手法，不碰后者。
- AddOns（UIAddOns）：外部 AddOn 是 `Tweaks/UIAddOns/` 下的 .dylib/.framework，`LCBootstrap` 在 LC 本体启动时设 `LCTweakFolder=UIAddOns` 经 TweakLoader 加载进本体进程；`LCAddOn.externalAddOns()` 扫描该目录进「设置 → 插件管理」，开关靠改名 `.disabled`（TweakLoader 跳过，重启生效），总开关 `LCAddOnsEnabled`。`LCUITweakHelper` 开放 registerTabBarItem/registerSettingsPage/registerURLHandler，运行时 `objc_getClass` 查找不链接宿主；settingsPage 的 identifier 由 dladdr 推导（framework 内为 `external.<名字>.framework`），builder 必须是无捕获的 global block。官方接口不开放 App 列表注入，故 App 页整合保留本体 patch。
- 权限：`LiveContainer/Info.plist` 已有相机/麦克风/定位/蓝牙/相册用途说明，宿主侧不用补。entitlements 免费 ID 开不了的（扩展虚拟寻址、内存上限）维持现状，兼容模式。
- 证书：LC 设置里已能导入 p12（`LCCertificateData` + `LCCertificatePassword`，`LCUtils.certificateData`），JITLess 直接复用，用户不用导第二次。

### Husk 侧（启动最小调用序列，Java/影视类）

照 `TLUnityView.launch()` 的 `.java` 分支提炼，路径全部参数化到 framework 目录：

1. `JITLess.prepare`（免 JIT 时）：`husk_codesign_chain_from_executable(主exe)` 取证书链 → `husk_aot_prepare(apks + java-runtime 下全部 .so, cacheDir, p12, password, tag, bundleID, progress…)` 把 .so 转签名 dylib；启动前 `setenv TL_NO_XMEM=1` + `tl_ld_set_aot_dir(cacheDir)`。
2. 分包：`husk_native_add_package(split)`（头文件注 at most three，官方传 15，取 3 以内稳妥——待实测）。
3. `husk_native_set_shared_storage(dir)`、`husk_native_set_system_files(<fw>/android-system/cacerts, <fw>/android-system)`。
4. `husk_java_set_runtime(<fw>/java-runtime, density)`、`husk_java_set_host(键盘/剪贴板/分享/方向回调)`、`husk_java_set_insets(...)`、`husk_java_set_night_mode(...)`、`husk_java_web_attach(screenView, webHost, scale, fresh)`。
5. `husk_java_launch(apk, dataDir, CAMetalLayer*, w, h, <fw>/Frameworks/libANGLE-shared.dylib, <fw>/cacert.pem)`。
6. 运行期：触控 `husk_unity_touch(phase,id,x,y)`（像素坐标）、返回 `husk_java_back()`、键盘文本 `husk_java_insert_text/delete_backward/text_action`、前后台 `husk_unity_set_paused(bool)`、状态轮询 `husk_unity_state()` + 日志 `husk_tl_attempt_log()`。
7. 元信息：`husk_tl_scan(paths,count)` 返回 JSON（含 engine 判定）、`husk_unity_package_name`、`husk_apk_orientation`。

写死 `Bundle.main` 的地方（shim 必须参数化）：`JITLess.bundledDirectory/runtimeLibraries`、`TLUnityView` 里 ANGLE/cacert/java-runtime/android-system 四个路径、`SigningCertificate.installedTeamID`（读 embedded.mobileprovision）。C 侧 API 本身全是参数，不用改引擎。我们的 shim 以插件 framework 目录（Documents/Tweaks/UIAddOns/AndroidEngine.framework）为根重算这些路径；证书链与 bundle ID 用 LC 本体的（插件重签时 identifier 即 LC bundle ID，与官方假设一致）。

## 数据目录

```
Documents/AndroidApps/<packageName>/
  base.apk (+ split-*.apk)     导入时拷贝，保留原文件
  meta.json                    scan 报告缓存（label/engine/orientation）
  icon.png                     导入时从 APK 提取的启动图标（最佳努力，失败用字母图标）
  data/                        传给 husk_java_launch 的 data_dir
Documents/AndroidShared/       /sdcard 共享存储
Library/Application Support/JITless/   AOT 转换 dylib 缓存（同官方）
```

放 Documents 是为了文件 App 可见、可备份；与 LC 的 `Applications/`、`Data/` 平级互不干扰。

## 文件级改造清单

本仓库新增（CI 时 overlay 到上游 LC 克隆树）：

| 文件 | 作用 |
|---|---|
| `host/patches/0001-android-apps-in-app-list.patch` | 上游 App 列表页接入：+ 菜单 APK 入口、网格安卓 cell/角标/点按/长按 |
| `host/overlay/LiveContainerSwiftUI/Android/LCAndroidEngine.swift` | dlopen/dlsym 封装、路径、JITLess prepare、启动/触控/生命周期 |
| `host/overlay/LiveContainerSwiftUI/Android/LCAndroidPlugin.swift` | 插件导入/解压/校验/递归重签/版本/删除/旧目录迁移，Documents/Tweaks/UIAddOns/ |
| `engine/shim/lc-android-addon.m` | 插件 constructor：注册设置页（版本/状态/免 JIT/日志）、导出 `lc_android_engine_ready` 供宿主探测加载状态 |
| `host/overlay/LiveContainerSwiftUI/Android/LCAndroidAppList.swift` | 安卓网格 cell + 机器人角标、APK 选择器、启动/长按菜单/安卓设置 |
| `host/overlay/LiveContainerSwiftUI/Android/LCAndroidStore.swift` | APK 导入/列表/元信息/图标提取/删除 |
| `host/overlay/LiveContainerSwiftUI/Android/LCAndroidViews.swift` | 全屏运行页（Metal 层、WebView 宿主、键盘、返回手势） |
| `scripts/build-host.sh` | 克隆 LC→apply patch→copy overlay→archive→嵌入 framework→打包 IPA |
| `.github/workflows/build.yml` | 改为双 job：engine(macos-26) → host(xcode-27) |

引擎侧：`engine/shim/` 除 console 桩外新增 UIAddOn 入口（constructor + 设置页，纯 ObjC/UIKit，不链接宿主）；其余宿主 shim（启动/触控/运行页）在 overlay 里。framework 链接 UIKit（设置页用），版本 bump 到 1.1 区分 UIAddOn 版。

## CI 构建

双 job 而非合并：引擎在 macos-26 池已验证能编（57.1 MB zip），LC 本体保留 xcode-27 池（上游用 Xcode 27.2，可能依赖 iOS 27 API，未验证降级）。两 job 独立并行、互不依赖，产物是两个 artifact：`AndroidEngine.framework.zip`（插件包）和 `LiveContainer-Android-unsigned.ipa`（本体，不含引擎，build-host.sh 有守卫检查），只发 artifact 不发 Release。用户自签装本体，再在 App 内导入插件 zip（落到 Tweaks/UIAddOns/，重启后出现在插件管理）。

## 风险与迭代预估

1. **免 JIT 在 LC 进程里未验证**：AOT dylib 用 LC 证书签名、由 LC 进程 dlopen，library validation 与签名标签（证书+bundle ID）理论上与官方壳等价，但 LC 的 bundle ID 经 AltStore 改写、7 天续签后 tag 变化需重转，都要真机确认。失败则退路是 JIT（StikDebug）先跑通。
2. **主进程单次启动**：引擎启动后不可复位，换应用/退出靠重启 LC；若某 APK 把进程搞崩或挂死，用户体验是 LC 闪退重启。影视 App 的加固/DRM/32 位 .so 仍可能直接跑不起来，与整合方式无关。
3. **WebView 与键盘宿主细节**：`husk_java_web_attach` 的层级、hitTest、键盘 insets 是照官方壳简化移植，影视 App 大量用 WebView 登录/选集，最容易在这里出「能开不能点」的问题。

预计真机迭代：编译过关 1 轮（overlay 代码未在 Xcode 验证过，Swift/C 互操作细节可能报错）、装机导入+启动 1–2 轮、免 JIT 与 WebView/键盘细节 1–2 轮，合计约 3–5 轮到「动漫共和国能打开播放」。
