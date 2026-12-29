# Andarium（Kernarium）深入研究：为翻译层引擎优化做准备

日期：2026-12-29。方法：官方站点、官方仓库 README/docs/源码目录、官方 release 说明与 AltStore source.json 逐项核实；二手说法单独标注可信度。只学架构与手法，不复制其代码到我们仓库（GPL-2.0-or-later，复制即触发相应义务；且任务明确不抄代码）。

我们的定位（对照基准）：LiveContainer 插件里的 Husk 翻译层，直装 APK、非完整系统；用户 iPhone 15 Pro Max / iOS 27.3.1、免费 Apple ID 自签；目标影视类 APK；流畅与功耗优先；不想每次启动完整安卓系统。

## 结论先行

1. **既有说法大方向对，细节多处要纠正**：UML 原生内核、LineageOS 24 / Android 17、KosmicKrisp、Zink、120Hz、AOT 默认 + 可选 JIT、iOS 26+ 均属实；但图形路径不是「客人直连 KosmicKrisp」，体积不是约 1 GB 而是 1.29 GB，后台不是「一律暂停」，AOT 只覆盖系统库与 boot oat、不覆盖应用代码，权限是「Increased Memory Limit 必需、Extended Virtual Addressing 可选」。详见第 2 节纠正表。
2. **它流畅的根源仍是真安卓**：真 framework/HWUI/SurfaceFlinger + 图形命令全程转发到 Metal、零像素回读。我们抄不了这一层本身；能抄的是它在呈现节拍、帧忙处理、shader 预热与缓存、内存预算账本、后台分级、热降帧上的工程手法——这些恰好对应我们现在最痛的滚动、闪烁、内存与功耗问题。
3. **它的 CPU 其实不快**：客人用户态代码是解释执行（gadget）或可选 JIT，靠 AOT 重写系统库 + 多核 + GPU 直通把体感撑起来。这反过来证明：影视场景里「GPU 路径对了、CPU 别做像素搬运」比 CPU 原生执行更决定流畅度——对我们是好消息，我们的 native 代码本就是原生 arm64。
4. **代价与我们定位冲突**：IPA 1.29 GB、完整系统启动（官方未公布秒数，第三方实测约 14–25 秒，可信度低）、客人 RAM 地板 1.5 GiB、免费签名内存受限。用户偏好直装形态的判断成立，不换路线。

## 1. 项目身份（已核实）

| 项 | 事实 | 来源 |
|---|---|---|
| 官方站点 | kernarium.com，Andarium 页 kernarium.com/andarium/ | [官网](https://kernarium.com/andarium/) |
| 官方仓库 | imxieyi/Kernarium，公开，main 分支；Andarium 源码在 `Andarium/`，运行时在 `darwin/`，共享宿主在 `GuestHost/`，安卓客人生产在 `android/lineage-24/` | [GitHub](https://github.com/imxieyi/Kernarium) |
| 开源/许可证 | GPL-2.0-or-later（个别文件 SPDX 例外，见 `LICENSES/`）；客人镜像内代码另有 Apache-2.0 等 | 仓库 README License 节、官网 FAQ |
| 最新版本 | **Andarium 1.4 build 27，2026-12-26**；IPA `Andarium-1.4-27.ipa`，**1,288,224,509 字节（约 1.29 GB / 1.20 GiB）** | [官方 source.json](https://raw.githubusercontent.com/imxieyi/Kernarium/main/sideload/source.json)、[Releases](https://github.com/imxieyi/Kernarium/releases) |
| 系统要求 | iOS/iPadOS **26+**，A14 / M1 或更新（实质是 Metal 4）；Apple Silicon Mac 以 iPad 模式运行需 macOS 27 | 官网、Andarium README Devices 节 |
| 分发 | 曾上 App Store，被苹果以 2.5.2 / 1.1 下架（复制安卓系统）；现 AltStore/SideStore source、GitHub IPA 手装、EU/日/巴 AltStore PAL；**官方明确支持装进 LiveContainer** | 官网、仓库 README |
| 客人系统 | LineageOS 24（Android 17，AOSP android-17.0.0_r1 + LineageOS fork），产品名 `lineage_andarium`，基于 Cuttlefish 链裁剪；无 Google 应用/Play 服务（可自装 Aurora Store、microG 需自理，签名伪装已开） | 官网 FAQ、[lineage-24 README](https://github.com/imxieyi/Kernarium/blob/main/android/lineage-24/README.md) |

注意：搜索结果里的 andarium.net / andarium.online 等站点不是官方（官方只有 kernarium.com 与 GitHub），其「iOS 27+、1.0 Build 9」等说法已过时/错误，不要引用。

## 2. 既有说法核实与纠正

可信度：**高**=官方原文；**中**=官方文档推导；**低**=第三方/社区。

| 既有说法 | 核实结果 | 可信度 |
|---|---|---|
| UML 原生内核 | ✅ 属实且更具体：主线 Linux **6.18 LTS** 以 User-mode Linux 编译为原生 arm64 代码、链接进 iOS 运行时框架，内核原生运行无模拟；**只有客人用户态程序被模拟**（iSH 式线程解释器 gadget，SMP 多核，上限 8 vCPU）。一个进程同时只跑一个客人。 | 高（仓库 README Overview、[architecture.md](https://github.com/imxieyi/Kernarium/blob/main/docs/architecture.md)） |
| 完整 LineageOS 24 | ✅ 属实（Android 17）。64 位系统 + 32 位应用 ABI（`zygote64_32`，按需启动 32 位 zygote）；4 KiB 客人页（宿主 16 KiB 页）；user 构建、SELinux enforcing、可选 Magisk root。 | 高（lineage-24 README） |
| Vulkan→Metal（KosmicKrisp/MoltenVK?） | ⚠️ **纠正**：是 KosmicKrisp，**明确不用 MoltenVK**（graphics.md 原文：no product links … MoltenVK）。且不是客人直连：客人 Vulkan 走 **Mesa Venus → Virtio-GPU/vhost-user → virglrenderer → KosmicKrisp → Metal**。 | 高（[graphics.md](https://github.com/imxieyi/Kernarium/blob/main/docs/graphics.md) Current path / Vulkan 节） |
| GL 经 Zink | ⚠️ **纠正/补全**：客人 GLES 3.2 是 **Virgl gallium**（`lib*_kernarium`，`ro.hardware.egl=kernarium`）；宿主侧 virglrenderer 用 **Zink（GL 4.6）over KosmicKrisp** 执行。链路：guest Mesa → Virtio-GPU/Virgl → vhost-user → virglrenderer → Zink/KosmicKrisp → MTLTexture → UIKit。 | 高（graphics.md、lineage-24 README Graphics 节） |
| HWUI 硬件加速 | ✅ 方向属实：真安卓 framework，HWUI/Skia/SurfaceFlinger 均为原装，绘制命令经上述 GLES/Vulkan 通道上 GPU。⚠️ 官方文档未直接点名 HWUI，此为「真系统必然如此」的推导；合成器是自研 hwc3 服务（composer，patch p0017），scanout 是原生 Metal 纹理直呈现。 | 中（推导） |
| AOT/JIT 模式 | ⚠️ **纠正范围**：AOT（1.1 起默认开）只把**安卓系统库 + 编译好的 boot*.oat** 提前重写成只读 blob（`UmlArm64Aot.framework`，无可执行分配），**不覆盖第三方应用代码**；应用代码走 gadget 解释器。JIT 可选、实验性，经 StikDebug 调试器准备可执行内存区（≤400 MiB），官方称 CPU 提升 >100%、宿主负载约降 5%，但 **32 位应用开 JIT 反而慢得多**。无 JIT 时靠 AOT+解释器，官方称仍流畅。 | 高（architecture.md Ahead-of-time code 节、1.1/1.2 release 说明） |
| 120Hz | ✅ 属实，细节：ProMotion 上可选、**默认关**（省电）；iOS 侧 display-link 节拍呈现（60Hz 时按客人 flush 呈现）；低电量模式或 <100Hz 屏自动压回 60；热状态分级降帧（MODERATE 封 60、SEVERE 起封 30，客人 displayconfig 层），可设「When hot: Full frame rate」关掉。 | 高（graphics.md Presentation、lineage-24 Thermal/High-refresh 节、Andarium README Heat and 120 Hz） |
| 内存/地址空间 | ⚠️ 补全：客人 RAM 地板 **1.5 GiB**；无 Extended Virtual Addressing 时启动实测可用连续地址空间，客人 RAM 上限压到 **1536 MiB**；`mem=` 是天花板非预留，客人 RAM 动态提交/释放；宿主 GPU 预算与客人 RAM、代码缓存等**统一分账**（architecture.md Budgets 公式，GPU 预算地板 352 MiB）；仅 critical 内存压力才渐进修剪客人 page cache + 释放宿主 GPU 缓存，明确不用「帧卡顿式全量 trim」。128 TiB 稀疏软件 MMU 客人任务空间。 | 高（architecture.md Memory 节） |
| 签名与权限 | ⚠️ **纠正**：**Increased Memory Limit 是必需权限**（缺了启动失败并给出修复引导），**Extended Virtual Addressing 可选**（付费开发者账号才有；没有就客人内存少）。免费 Apple ID 可用、7 天过期；AltStore 2.2+ 保留 increased memory limit，SideStore 默认不保留。装进 LiveContainer 时同样需要 LC 带 increased memory limit。JIT 与签名无关，必须 StikDebug（LC 内点 Turn on JIT）。AltStore PAL 版无 JIT、后台必暂停。 | 高（官网 Memory/JIT/LiveContainer 节、1.1 release 说明、Andarium README Targets 节） |
| 体积约 1 GB | ⚠️ **纠正**：1.4 IPA **1.29 GB**，且客人 data 盘另占空间（可调、可快照）。我们插件 57 MB，差 22 倍。 | 高（source.json） |
| 后台暂停 | ⚠️ **纠正**：三种后台模式——暂停（默认）、Keep media playing（音乐/播客后台续播，锁屏控制）、Picture in Picture（小窗续跑）；仅 AltStore PAL 版强制暂停。 | 高（官网 Background modes、Andarium README Background 节） |
| 启动耗时 | 官方未公布秒数。第三方：竞品 Nestvane 作者 2026-11 实测约 25 秒到桌面（iPhone 17 Pro、旧构建）；一段 1.2 录屏约 14 秒。**可信度低**，只能说「十几到二十几秒量级」，与我们秒开不在一个档。 | 低 |
| 视频编解码 | ✅ VideoToolbox 硬编硬解 H.264/HEVC + VP9 硬解，经 Virtio video → Codec2 V4L2 HAL；**AV1 仍是软件解码，HDR 按 SDR 渲染**——影视场景这点不如 ALink 的宣传口径。 | 高（lineage-24 Hardware video 节） |

## 3. 架构深挖

### 3.1 总体分层

```
iOS App (Andarium, Swift/UIKit, GuestHost 共享宿主)
  └─ Kernarium 运行时框架 (darwin/: runtime / cpu / memory / device / platform)
       ├─ UML 内核 6.18（原生 arm64，链入框架，__TEXT,__uml_elf 段原地运行）
       ├─ CPU 引擎：gadget 解释器（默认）/ arm64 JIT（StikDebug）/ AOT blob（系统库）
       ├─ 设备：Virtio-GPU / sound / video / input / block(UBD) / vsock / camera / gnss …
       └─ 客人：LineageOS 24（init/zygote/system_server/SurfaceFlinger/ART 全真）
```

关键设计取向（architecture.md）：依赖方向单向强制（app→emulator/device→runtime→cpu/memory/platform）、架构审计测试守边界；每进程一个客人、一个 JIT 缓存预算；客人 RAM 认领后不轻易归还（hand-back 协议），失败客人要求新进程——**它用「进程即虚拟机」的粗粒度换简单与隔离**，这正是我们插件形态做不到、也不必做的。

### 3.2 图形与合成（最值得学的一层）

- **命令转发、零像素回读**：客人 Mesa（Virgl GLES / Venus Vulkan）发命令，Virtio-GPU 传输，宿主 virglrenderer 在**每 context 独立 driver 线程**执行（一个应用首次编译 shader 不堵别的帧），fence 异步退休（deferred fences、有界 poll 退避），最终 MTLTexture 直呈现；形状不匹配才 CPU 回读，Venus scanout 保持原生 Metal 纹理。
- **帧忙不回读、不撕裂**：scanout 纹理还忙时**保持上一帧画面**，就绪后再呈现；画面被扣 100 ms 且 flush 不断时，下一 flush 最多等 GPU 约一帧（16 ms），等不到继续扣、100 ms 后再试。客人无法区分呈现帧与丢弃帧——**呈现层主动丢帧保节拍**，而不是让客人等。
- **节拍**：iOS 60Hz 按客人 flush 呈现，120Hz 时 display-link 节拍（`present_pacer.hpp`）；客人侧靠 DRM vblank 节拍（不用不可靠的 present fence）；120Hz 时给客人单个 120Hz EDID 模式，安卓按内容/热上限自行降档。
- **shader 缓存工程**：Metal 每进程 shader 缓存索引无上限 API，启动时在建 Metal device 前超限即删（`GuestHost/Sources/MetalShaderCache.swift`）；Mesa 磁盘缓存每进程目录+容量上限、用 lock-free 一文件一条目格式（数据库格式持文件锁会让 iOS 杀挂起应用）；**图形程序预热**：按安卓版本录制系统应用的 graphics programs（`prewarm.jsonl`），启动时在独立线程提前编译，首屏少编译（`prepare_graphics_programs`）。
- **内存预算与拒绝语义**：GPU 预算统一分账（见 2 节）；预算拒绝以 `VK_ERROR_OUT_OF_DEVICE_MEMORY` 形式回给客人而非 abort；客人可查询 GPU 预算/用量/拒绝并订阅压力事件，lmkd 据此回收缓存的 GPU 持有者。上下文队列有界（每 context 至多 24 batches、staging 至多 32 MiB），释放后仍被 driver 读取的页有上限（iOS 64 MiB）。

### 3.3 输入 / 音频 / 网络 / 文件系统 / Binder

- **输入**：Virtio-input，触控 10 点、固定 0..32767 坐标，取消触控走 `cancel_touch` 而非抬起（防误触发点击）；硬件键盘/鼠标/手柄/Pencil 热插拔；侧键（Back/Home/Overview/音量/电源）为常驻 virtio 设备。
- **音频**：Virtio sound，客人 primary fast-mixer 5 ms `SCHED_FIFO` 输出 + 2048 帧 deep_buffer 双子流；AAudio 回调容量 2 bursts、underrun 时增长；后台媒体模式有专门的静音检测与「cushion」计划。影视相关：音频时钟与视频同步在真安卓 AudioFlinger 里，我们没有这一层，只能学「小缓冲+欠载自适应」原则。
- **网络**：libslirp 用户态 NAT（eth0 管理网 10.0.2.0/24）+ 客人内虚拟 Wi-Fi（`virt_wifi` wlan0，SSID VirtWifi），应用只看到 Wi-Fi；支持端口转发、局域网设备发现（1.4）。
- **文件系统**：恰好两块盘——只读 system 盘（GPT + 五个 zstd EROFS 分区 + APEX）与可写 data 盘（sparse GPT、ext4 userdata、UBD discard）；快照是 APFS clone；更新前自动快照、boot_completed 后删除。
- **Binder**：真内核 binder 驱动 + 真 system_server，Binder 语义天然完整——完整系统独有，抄不了；我们只能继续模拟子集。

### 3.4 ART 与代码执行（JIT-less 场景怎么做）

三层分工，值得对照我们：

1. **客人 ART 照常跑**：dexopt/boot image/ART JIT 都是客人代码，被 gadget 解释或 JIT 翻译执行；ART 编译目标 ARMv8.2-A+LSE，明确不要 PAC/BTI/MTE/SVE。
2. **AOT 重写系统热代码**：`tools/aot` 把系统库与 boot oat 重写成只读、无重定位 blob，运行时按 SHA-256 + 内核 immutable 标记验明正身才原生进入，异常/未内联指令干净退出回引擎；与 release 强绑定（ID+manifest+system 哈希全对才启用）。**这是「无 JIT 也能流畅」的核心**：热路径代码提前翻译、只读共享、零可执行分配。
3. **可选真 JIT**：StikDebug 准备 RX 区后 arm64 JIT 引擎接管，CPU >+100%；无 JIT 自动回退 gadget，不卡启动。

对照我们：我们的 native 代码原生执行、Java 侧是翻译层自写框架，瓶颈不在指令执行而在 UI 绘制与像素搬运。所以 AOT 思想对我们的对应物是**转换结果缓存与预热**（dex 转换、shader、字体、图片解码缓存的跨启动复用与校验绑定），不是指令翻译。

### 3.5 启动流程与功耗

- 启动：Home 选内存/分辨率/存储 → 运行时加载 → 内核启动 → init/zygote/system_server → 桌面；首次启动走 Setup Wizard（4 步）；**首次启动不编译任何东西**（`precompile-first-boot-apps.py` 预编译）、关 boot animation、RCU grace period 在 boot_completed 前保持 expedited、zram（RAM 一半）在 boot_completed 后才开、boot 后回收缓存的 boot-helper 进程、PinnerService 不钉 Launcher。慢启动有耐心阈值后给 Stop/反馈入口，日志带阶段耗时。
- 功耗：后台三模式（暂停/媒体续播/PiP）；空闲传输阻塞等待（in-process transport idle 时 block，只被客人消息/事件唤醒，无轮询）；请求门（request gate）在切后台时扣住 GPU 请求、避免 GPU 被回收后还碰 Metal；热分级降帧；120Hz 默认关、低电量压 60；内存压力只在 critical 时渐进动作。**原则：没活干就睡、降级先降帧率不降功能、所有等待有界。**

## 4. 源码指路（只读学习，不复制）

| 想学什么 | 去看 |
|---|---|
| 总边界与契约 | `docs/architecture.md`（内存预算、AOT、设备、生命周期）、`docs/graphics.md`（图形全栈契约） |
| 呈现节拍/帧忙处理 | `darwin/device/gpu/`（`present_pacer.hpp`、`deferred_fences.hpp`、memory_pressure）、`GuestHost/Sources/GuestDisplay.swift` |
| shader 缓存/预热 | `GuestHost/Sources/MetalShaderCache.swift`、`MesaShaderCache.swift`、`tools/graphics-recording/`、Andarium README Graphics programs 节 |
| AOT 重写 | `tools/aot/`（README + libraries.txt）、`darwin/cpu/arm64/aot/` |
| 解释器/JIT | `darwin/cpu/arm64/gadgets/`、`darwin/cpu/arm64/jit/` 及各自 README |
| 后台/暂停 | Andarium README Background 节（PauseController、MediaCushionPlan）、architecture.md Idle transport and request gate |
| 内存账本 | `darwin/runtime/guest_memory_budget.hpp`、`platform/gpu_budget.hpp`、`memory/guest_ram_commitment.cpp` |
| 安卓客人裁剪 | `android/lineage-24/README.md` 全文、`overlay/`（thermal、sensors、vibrator、gnss、edges 等 HAL） |
| 优化试错史 | `docs/optimization-history.md`（数百条 Accepted/Rejected/Measured，是「什么别再试」的宝库） |

## 5. 可迁移手法清单（对翻译层插件）

我们现状基线（据 PERFORMANCE / CORE-REWORK / ENGINE-ROADMAP，2026-12-29）：Java UI CPU 软件绘制 + 整帧上传；双缓冲 present、脏带上传、120Hz 节拍、420v 第一步、地址分档探测已落地或进行中；渲染默认 1.5x。

| # | 手法（原理） | 我们差距 | 难度 | 预期收益 | 风险 |
|---|---|---|---|---|---|
| 1 | **图层 GPU 合成**：每图层独立纹理、滚动只变换不重绘、视频层独立纹理直合成（对应其 scanout 纹理直呈现+命令转发） | RenderNode 仍是位图贴图，滚动全量重绘 | 高 | 最高：滚动 fps 档位跃升、功耗降 | 语义对齐（裁剪/混合/圆角）、缓存失效；月级工程，先做热点子集 |
| 2 | **呈现层主动丢帧保节拍**：帧忙保持上一帧、等 GPU 有界（约一帧）、超时丢弃不回读 | present 与绘制耦合，慢帧直接拖节拍、闪烁 | 中 | 观感流畅度、去闪 | 丢帧策略调不好会显「跳」；需帧时间分布数据 |
| 3 | **shader/程序预热 + 有界缓存**：按版本录制常用 graphics programs 启动独立线程预编译；缓存容量上限、超限启动前清理、lock-free 条目格式 | ANGLE program 首次编译卡首帧；缓存无界/无预热 | 中低 | 冷启动与首屏、切应用不卡 | 预热占启动 CPU 与电量；缓存键须绑引擎版本+证书轮换失效 |
| 4 | **统一内存预算账本**：进程上限拆分给 UI 位图池/解码队列/GPU 纹理/代码缓存，拒绝以可恢复错误返回；critical 压力才渐进回收 | 各模块各自分配，jetsam 靠事后收紧队列 | 中 | 稳定性（免费签名低内存档） | 预算定错会误杀功能；需真机 footprint 数据校准 |
| 5 | **后台/空闲分级**：暂停 UI 节拍、媒体续播保活、PiP 式小窗；空闲阻塞等待零轮询；切后台扣住 GPU 请求 | 空闲静默初步，媒体与 UI 未分级 | 中低 | 功耗、后台被杀率 | LC 宿主生命周期约束；音频会话与宿主冲突 |
| 6 | **热/低电量降帧阶梯**：thermal 分级封帧率（120→60→30）、低电量压 60、用户可关 | 120Hz 节拍已跟随，无热策略 | 低 | 长时间播放不烫、不掉档崩 | 降帧被用户感知为卡；阈值需实测 |
| 7 | **每 context 独立线程 + fence 异步**：一个应用编译 shader 不堵别的帧；提交队列有界、拒绝单条不连坐 | 渲染线程单点，编译/上传堵帧 | 中 | 多应用/切应用流畅 | 线程与锁复杂度；ANGLE context 共享规则 |
| 8 | **AOT 式缓存绑定校验**：转换/编译产物与输入哈希+版本强绑定，验不过就回退重算，状态一行日志可查 | dex 转换缓存跨证书轮换失效是痛点 | 低中 | 冷启动、更新后首开 | 哈希校验成本；存储占用 |
| 9 | **启动阶段耗时与慢启动 UX**：阶段打点、耐心阈值后给停止/反馈、首启不编译 | 启动黑盒，慢了只能等 | 低 | 可诊断性、用户信任 | 无 |
| 10 | **分辨率/密度显式档位**：1.0/0.5 步进/Native，内存随档位联动警告 | 已有 1.5x 默认，档位与内存未联动 | 低 | 低内存档可用性 | 画质取舍需用户可感知 |

**完整系统独有、抄不了**：真 HWUI/SurfaceFlinger/Binder/system_server、真 ART 与 dexopt、32 位 zygote 与完整 ABI、SELinux/权限模型、Magisk root、快照/多 profile、多任务与系统设置、WebView 完整栈。这些正是它 1.29 GB 与十几秒启动换来的；我们以 57 MB + 秒开 + 直装换兼容性子集，是已定的取舍，不因本次研究改变。

## 6. 对我们路线的一句话建议

按 6→3→2→5→4 的顺序先吃低难度项（热降帧、预热缓存、丢帧保节拍、后台分级、内存账本），它们直接对应影视场景的烫、卡、闪、耗电、被杀；图层 GPU 合成（#1）仍是阶段 3 的主攻，但可用 #2/#7 的呈现层改造先把「慢帧不拖垮节拍」做出来，让软件绘制的现状先稳住 60 档观感。

## 来源

- 官网：https://kernarium.com/andarium/ 、https://kernarium.com/
- 仓库：https://github.com/imxieyi/Kernarium （README、docs/architecture.md、docs/graphics.md、docs/optimization-history.md、Andarium/README.md、GuestHost/README.md、android/lineage-24/README.md）
- 版本与体积：https://raw.githubusercontent.com/imxieyi/Kernarium/main/sideload/source.json 、https://github.com/imxieyi/Kernarium/releases
- 第三方启动耗时（低可信）：https://atomsprout.com/nestvane/docs/comparison/
