# LiveContainer + Husk 安卓模块计划

目标：在 LiveContainer 内直接导入、安装、运行 APK。安卓引擎以独立 framework 模块形式安装/更新，LiveContainer 本体做宿主侧支持。

## 已确认
- Husk 有完整源码，GPL-2.0-or-later；包含翻译层、QEMU 模拟、Java framework、iOS App 壳与构建脚本。
- Husk 构建需要 Mac + Xcode，另需 meson/ninja/pkg-config/python3/xcodegen/qemu-img/Rust(aarch64-apple-ios)。PS4 层不在仓库内，本项目排除 PS4。
- LiveContainer 有 AddOns、TweakLoader（支持 .framework）、LiveProcess 辅助进程。

## 范围（第一期）
只做 Husk 翻译层（arm64-v8a 原生代码 APK），不做 QEMU/LineageOS、不做 PS4。理由：体积、构建复杂度、启动速度、与 LiveContainer 的进程模型更契合。
第二期再评估纯 Java/Kotlin 应用覆盖与 QEMU 兜底。

## 架构
- `AndroidEngine.framework`：由 Husk 翻译层 + Java framework + 资源打包，暴露 C/ObjC 入口（install/launch/stop），不自动运行，不含 UIApplicationMain。
- LiveContainer 宿主改造：
  - 应用模型增加 type=android，APK 导入/解析（包名、图标、版本、分包/OBB）、列表与数据目录隔离。
  - 模块管理：下载/导入 framework、校验哈希、用当前证书签名、版本与启停。
  - 启动：经 LiveProcess 独立进程加载引擎，传 APK 与数据目录；接管全屏画面、触控、键盘、音频、生命周期与退出回收。
  - Info.plist 增加相机/麦克风/定位/蓝牙等用途说明；entitlements 增加扩展虚拟寻址与提高内存上限（付费账号/TrollStore 才完整生效）。
  - JIT：为运行引擎的进程开启（StikDebug 等），无 JIT 时走 Husk 的 Play without JIT 路径（需导入签名证书）。
- 许可证：LiveContainer AGPL-3.0 + Husk GPL-2.0-or-later，合并分发须开源对应源码，只能侧载。

## 里程碑
1. 审计 Husk 构建：只编翻译层，产出可签名的 framework，确认入口与资源路径假设。
2. LiveContainer 最小改造：APK 导入列表 + 模块管理 + LiveProcess 启动一个示例 APK。
3. 真机验证：签名方式（SideStore/AltStore/TrollStore）、JIT、无 JIT、内存与崩溃回收。
4. 兼容性：分包/OBB、存档保留、横竖屏、返回键、手柄、音频。
5. 发布：CI（macOS runner）构建 IPA + 引擎模块包，附源码与许可证。

## 约束
- 本机为 Linux，无 Xcode，不能在此编译/签名 IPA；构建走 Mac 或 GitHub Actions macOS runner，真机测试需用户 iPhone 配合。
- 第一期以影视类 APK 为主（红果短剧、番茄小说、芒果视频、动漫共和国等），免 JIT 启动优先，不承诺 ALink 那种完整安卓系统体验（系统设置、microG、32 位应用等）。
