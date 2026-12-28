# 个人安卓学习

自用研究项目：在 LiveContainer 内直接导入、安装、运行 Android APK。

## 路线

- 宿主：LiveContainer（AGPL-3.0），做 APK 导入/列表/数据隔离、引擎模块管理、权限声明。
- 引擎：Husk 翻译层（GPL-2.0-or-later），打包为独立 `AndroidEngine.framework` 模块，在 LiveProcess 独立进程中运行。
- 只做翻译层，不做 QEMU/完整安卓系统、不做 PS4。
- 主要目标：影视类 APK（红果短剧、番茄小说、芒果视频、动漫共和国等），免 JIT 启动优先。
- 构建：GitHub Actions macOS runner 产出未签名 IPA，本地用 AltStore 等自签安装。
- 先自用；若以后分发给他人，再按 AGPL/GPL 整理对应源码与许可证。

## 上游版本（钉住）

- LiveContainer: `527ea7ec64b4a2ac9de4016cc7d20969a32e81f1`
- Husk: `44cbf400f872975151dec45c94b69e5d22d73e4e`

## 文档

- [项目计划](docs/PLAN.md)
- [审计记录](docs/AUDIT.md)

## 里程碑

1. CI 基线：GitHub Actions 能编出未签名 LiveContainer IPA（验证构建链）。
2. Husk 翻译层单独构建，产出可签名 framework，补齐 Java runtime 资源来源。
3. LiveContainer 宿主改造：APK 导入列表 + 模块管理 + LiveProcess 启动示例 APK。
4. 真机验证：免费 ID 自签、免 JIT、目标影视 APK 实测。
