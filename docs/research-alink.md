# ALink Apps+ 深入研究：架构、性能机制与可迁移手法

日期：2026-12-29。对象：ALink Apps+ 1.4.6 Build 348（pcgger/alink-apps-plus，闭源）。
方法：官网与 GitHub Releases 全版本梳理 + 官方 IPA v1.4.6 黑盒结构分析
（`alink/list.txt` 文件清单、`alink/strings.txt` 主二进制字符串索引）。
只学架构与手法，不复制其代码/资源。前置结论见 ALINK-ANDARIUM.md、CORE-REWORK.md，本文只写深一层的新增量。

证据分级：**【官网】**官网/release 原文；**【实证】**清单/字符串直接证明；
**【推断】**多条证据推导；**【未证实】**公开资料找不到或互相矛盾。

## 结论先行

1. **ALink 不是翻译层，是「完整 AOSP + 薄 HAL shim + 宿主原生能力」**【实证】：
   IPA 解压约 1.62 GB，其中 Android rootfs 1.19 GB（4,563 条目）、iOS 主二进制
   420 MB、Linux 环境 8.3 MB。自研的 Android 侧文件普遍只有几十到几百 KB
   （composer3 服务 241 KB、codec2 服务 241 KB、mapper 87 KB、libGLESv2_alink
   68 KB），核心全在宿主二进制里。边界划分是它最值得学的：**Android 侧只做
   接口兼容面，GPU 合成、解码、WebView、传感器全转给 iOS 宿主**。
2. **在用户的设备上（iPhone 15 Pro Max / iOS 27.3.1 / 免费 Apple ID），ALink
   也没有 JIT、也没有两项权限**【实证+推断】：字符串明说 iOS 26+「检查所有
   代码」的设备上不能运行时生成代码（"the app cannot run faster on such a
   system yet"）；免费 ID 进省地址/兼容档。它流畅靠的不是 JIT，而是
   **AOT 预翻译 + decoded-code 跨运行缓存 + 真 HWUI GPU 绘制 + 宿主零拷贝合成
   + VideoToolbox 硬解**。这意味着我们的 JIT-less 路线在同等签名档位下并不
   先天吃亏，吃亏的是 UI 绘制与合成这两项。
3. **省地址（Fewer addresses / slots）是默认档，不是降级档**【实证】：
   设置文案原文 "Fewer addresses runs more apps; Standard starts a little
   faster and needs Extended Virtual Addressing. Both run 32-bit apps.
   Automatic: Fewer addresses." 无扩展 VA 时可用连续地址段约 **4992 MiB**
   （字符串注释中的实测值），引擎内部叫 `memory by slots`，标准档叫
   `the usual one`（大连续 arena 直映）。1.4.4 release 标题明示
   「双引擎：标准 + 省地址」【官网】。
4. **它把性能决策全部自动化**【实证】：性能设置只有 Run faster（JIT）与
   地址模式两项，没有帧率/分辨率/内存的用户开关；idle 降刷新、thermal 降档、
   JIT 连续崩溃自动熔断、内存水位分级 shed 全是内部自适应。设置面极简与
   我们「流畅/功耗优先、少调参」的取向一致，可直接借鉴。
5. **影视场景它投入最重的不是解码器本身，而是「不让应用选错解码路径」**
   【官网+实证】：连续三版（1.4.4–1.4.6）拦截抖音 ByteVC2 私有软解档位、
   双入口 Hook 重定向到 VideoToolbox 硬件 HEVC、AV1 按芯片门控广告、
   3 GB 机型防 OOM。红果/芒果等字节系与国产影视应用正是这类手法的受益者，
   也是我们最该补的一课。

## 1. 版本演进（能证实的部分）

官网只列 1.4.1–1.4.6 并链接 GitHub 完整历史【官网】；GitHub 仓库只有
README + IPA releases（42 个 release、1 个 commit），无源码【实证】。
早期逐版 changelog 未被索引完整呈现，下表只写可证实项。

| 版本 | 日期 | 关键点 | 来源 |
|---|---|---|---|
| ALink Apps 1.1.2（App Store 前身） | 2026-12-04 | 逐条解释 arm64 程序，明确不生成代码、较慢；体积 1334 MB | 第三方镜像转述 |
| Plus 1.1.3–1.1.4 | 12-08 前后 | 免费 ID 自签起初不生效，后补兼容模式；三档签名成型 | 第三方+作者文 |
| 1.2.10 / 1.3.2 | 12-19 / 12-23 | 相机、横屏、存储可调；两项权限说法稳定 | 作者署名文 |
| 1.3.3 Build 296 | 12-23 | 加固应用闪退（sys.use_memfd、AOT 内联 Hook 失效）；Edge 159 原生 Fence Sync + AHardwareBuffer 零拷贝；自签小地址空间保护；切后台立即释放缓存省电 | GitHub release |
| 1.3.4 Build 305 | 12-25 | Flutter 混合合成视频页倒置修复且保留零拷贝；AOT 热路径误降级修复（称 libc.so 保持 100% 原生 AOT）；容器 VPN + WKWebView 代理桥 | GitHub release |
| 1.4.0 Build 322 | 12-26 | microG 按需下载、32 位支持；VT 零拷贝视频颠倒/绿屏修复；虚拟相机、PiP、蓝牙、Face ID；应用分身 ≤7 | GitHub release |
| 1.4.2 Build 324 | 12-26 | 分身按需懒启动（防开机存储挂载超时）；系统调用 4 KiB 邻页保护重试 | 官网+GitHub |
| 1.4.3 Build 325 | 12-26 | 1080p 零拷贝：32BGRA 帧（含 1920×1088→1080 裁切）GPU 零拷贝裁切，去掉 34 ms 表面滞留与同步 gl.Finish() 阻塞；消除点击闪屏 | GitHub release |
| 1.4.4 Build 332 | 12-26/27 | 「双引擎：标准 + 省地址」明示；分包+OBB、32 位大包快装；VT 硬件 H.264 录像编码；跨版本解码缓存 ALDC0008；空闲分身静默按需唤醒 | 官网+GitHub |
| 1.4.5 Build 338 | 12-27 | 抖音 ByteVC2 双入口 Hook 到 VT 硬件 HEVC、解除渲染线程阻塞；未装 32 位包时 microG 注册修复；暖切换展开实时截图消黑闪；解码缓存连续 2 次未就绪才清 | 官网+GitHub |
| 1.4.6 Build 348 | 12-28 | 系统调用与 sys_clone 无锁热路径、NEON 帧转换、原生 420v 零拷贝、消除 PROT_EXEC 邻页 JIT 保护风暴、温控降频阈值；VT AV1 硬解（A17 Pro+ 自动启用）；第三层 ByteVC2 拦截；3 GB 机型防闪屏/OOM；500 ms 周期音频卡顿根治；microG 统一签名；标准模式开放原生安卓设置 | 官网+GitHub |

演进主线【推断】：1.3.x 补兼容面（VPN/WebView/加固/网络）→ 1.4.0 补系统
能力（microG/32 位/分身/蓝牙）→ 1.4.3–1.4.6 全力打视频零拷贝、解码路径
拦截与热路径性能。发布节奏极快（12-26 一天四版），靠的是崩溃日志驱动的
小步热修，不是大版本规划。

签名三档【官网原文】：TrollStore 最快（运行时翻译成设备代码、内存更多）>
付费开发者签名（无代码翻译加速；两项权限决定是否进兼容方式）> 免费个人 ID
（兼容方式：更慢、内存更少、大型应用可能不稳，7 天过期）。
注意官网面向用户的名字是「兼容方式」，「省地址」是引擎/设置里的名字，
公开网页没有一句话把两者等同【未证实等同，但字符串与 1.4.4 标题互证，
可信度高】。

未证实项：Apps+ 的 120 Hz 官方宣称（官网/release 均无；但字符串有 120 帧
统计，见 §3）、启动秒数、帧率/功耗实测数据、省地址的地址空间数值与预留
算法细节、TrollStore 是否仍需手动 Open with JIT。

## 2. 结构深挖（清单 + 字符串）

### 2.1 包结构：靠体积换兼容，裁剪只在 HAL 层

【实证】`system/` 是 Android 根目录，真 `/system` 在 `system/system/`
（790 MB），APEX 已预展开 373 MB（`/system/apex/*.apex` 只剩约 14 KB 的
占位文件），vendor 22.3 MB。`.so` 共 1,131 个 378 MB，同名同大小重复
至少 128 组约 64.5 MB（libc++.so 出现 16 次）——基本没做跨 APEX 去重。
APK 67 个 298 MB，framework.jar 48 MB、boot-framework.oat 72 MB、
Settings.apk 93 MB（打包日时间戳，被大改）、libhwui.so 13 MB、
surfaceflinger 9.2 MB、libart.so 12.8 MB。APEX 路径带 `BP4A.251205.006`，
是 Android 16 世代主线/GSI 构建【推断】。

【实证】裁剪发生在硬件服务层，不在 Java framework 层：HAL 服务只有
composer3、allocator、codec2、sensors、vibrator（均为 .alink 自研薄 shim）
+ audio/camera/health/power/keymint 的 example 改造版；GNSS、蓝牙、Wi-Fi、
RIL、NFC、USB、Thermal、指纹、DRM、Vulkan 均无 HAL 服务二进制，但 Java 侧
wifi/bt/nfc/tethering 等 APEX 与 service jar 全部保留。framework 以为服务
存在，底层返回空实现或由宿主注入——兼容性最好，体积与内存最难看。

【实证】无头启动：没有 SystemUI、没有 Launcher3，只有 238 KB 的
`AlinkHome` 做 HOME 占位、70 KB 的 `AlinkWebView` 转发 WKWebView、
8.6 KB 的 `AlinkMiPush` 做小米推送 stub。`seed/data/` 是空目录，没有预置
/data。init 被替换：`ainit` 仅 115 B，另有 `alink_apexd`（86 KB）、
`alink_vold`（103 KB）、`alink_netd`（270 KB）做接口兼容；108 个 .rc 文件
原样保留但大概率只解析子集【推断】。`alink-links.txt`/`alink-attrs.txt`/
`alink-devices.prop`/`services.txt` 是首次启动重建符号链接、权限、设备节点
的装配清单（ZIP 保不住 rootfs 语义）【推断】。

### 2.2 图形栈：真 HWUI + 宿主合成，ANGLE 借系统 WebKit 的

【实证】保留真 surfaceflinger + libhwui（Skia/RenderEngine 静态链接在内，
无独立 libskia.so）；composer3/allocator/mapper/EGL/GLES 的 guest 侧全是
薄 shim（28–241 KB）。宿主侧字符串有四条系统 WebKit 的
`libANGLE-shared.dylib` 路径、`EGL_ANGLE_iosurface_client_buffer`——即
**借用 iOS 系统自带 ANGLE**，包内 Frameworks/libGLESv2（4.3 MB）更像
shim/裁剪层【推断】。零拷贝呈现有直接日志串：
`AHardwareBuffer EGLImage bound directly to IOSurface`、
`windows are drawn into their buffers in place`、
`the host puts the layers together (first frame: %d layers, %d of them
drawn by the GPU in place)` + `/dev/alink_display`——宿主做 layer 合成，
guest composer 只作兼容面【推断】。`surfaces share their pixels with the
host` 与 `are read back` 两种路径并存，说明零拷贝有回退档。
视频纹理有 samplerExternalOES→sampler2D 着色器改写串。Vulkan 只有
219 KB loader、无驱动，基本缺席【实证】——主路径就是 GLES，影视场景够用。

【实证】120 Hz 是内部明确目标（官网未宣称）：`120 frames in %.0f ms;
putting one on the screen: %.2f ms`、帧间隔分桶（under 10 / 10–14 /
14–20 / 20–34 / 34–60 ms）、`slow-120: gl_wait/gl_finish/sync_mk/
sync_wait/yuv/vdec/vcopy/guards` 分项计时、CADisplayLink +
preferredFrameRateRange、`IA_REFRESH/IA_IDLE_REFRESH/IA_REFRESH_SHIFT`。
fence 策略是异步优先：`frame fence wait timed out (>200 ms, keeping
async fences enabled)`，失败才退同步。无 CAMetalLayer/MTLDevice 字符串
——呈现是 ANGLE-on-IOSurface + CADisplayLink 节拍，不是自研 Metal
合成器。这对我们现有 ANGLE 路线是利好验证：不需要换 Metal。

### 2.3 媒体栈：codec2 薄转发 + 软解兜底 + 编码档位拦截

【实证】自研 `c2-alink-service` 241 KB + vendor `media_codecs.xml`
声明「硬件」codec；同时完整保留 swcodec APEX（31.9 MB、97 个 .so，
含 dav1d+gav1 双 AV1 软解、5 MB 的 AV1 软编码器——明显未裁剪的死重）。
宿主链接 VideoToolbox，VTDecompressionSession 符号齐全，像素格式标签
`4K 420v/420f`、`videozc`、`yuvfast`；零拷贝帧有缓存池且内存压力下
可裁剪（`trimmed %d cached video zero-copy frame(s)`、
`[video-pool] reused/submitted`），session 复用与预滚恢复
（`reused session for %s %d by %d`、`[preroll] decoder restored`）。
编码侧 VTCompressionSession 硬件 H.264（1.4.4 录像）。

【实证+官网】AV1 是门控而非全开：1.4.6 称 A17 Pro+ 自动启用、旧机型
安全隐藏；字符串里同时有 `an AV1 input is not taken` 与 `IA_FORCE_AV1`
开关——即默认拒绝/按芯片放行，宁可不向安卓层广告，也不要应用选了软解
或崩溃。ByteVC2 被系统性剥档：`armed bytevc2 filter hook`、
`stripped %d bytevc2 gear(s) from MediaInfo`、改写配置 JSON 的
`blockedCodecs:["bytevc2","266","h266","vvc"]`——**在应用拿到档位表
之前就删掉它解不了的编码**，而不是解码失败后再兼容。

【实证】DRM 是空白：有 drmserver 与接口库，但无 widevine/libwv/clearkey
任何文件名。需要 Widevine 的正版影视内容它同样播不了——不要误以为
同类产品已解决 DRM，我们给用户的预期应与此对齐。

### 2.4 运行时：AOT + decoded-code 缓存 + fragment 解释，JIT 是锦上添花

【实证】三层执行：① AOT 预翻译（Mach-O section `__aot__n/__aot__s`，
`translated ahead of time: %u units, %u parts, %.1f MiB of host code`，
开关 IA_NO_AOT）；② JIT 运行时翻译（UI 叫 Run faster，
`translated at run time: ... instructions ... in %.1f MiB of host code`，
pthread_jit_write_protect_np，代码页三档文案：系统代码内存单线程写 /
双映射调试模式 / 不可用）；③ 无 JIT 时靠预解码 fragments/records 逐条
执行（`%.2f%% the interpreter`、`one instruction at a time or in the
engine` 的 profile 串）。boot image 预编译：framework/arm64 127.7 MB
（boot-framework.oat 72 MB + boot.oat 11.5 MB + .art 11 MB），
services.odex 单独预编译——zygote 直接 mmap，首次启动不现场 dex2oat。

【实证】JIT 可用性矩阵与我们处境直接相关：文案称开发者证书/个人 ID/
TrollStore 可 Run faster（靠 get-task-allow 调试式双映射），但
`Devices like this one on iOS 26 and later check all code before it
runs; the app cannot run faster on such a system yet`；且不用
dynamic-codesigning（注释明说 A12+/iOS 15 TrollStore 给不了、签了
启动即退），TrollStore 版靠另一条路。还有熔断：连续两次做代码后崩溃
自动关 JIT。外部 JIT 工具链串：apple-magnifier://、stikdebug://、
ask-trollstore。**对 iOS 27.3.1 的用户：ALink 大概率也无 JIT，
靠 AOT+缓存+解码层**【推断】。

【实证】decoded-code 跨运行缓存是启动优化核心：`decoded-code.bin` +
魔数 ALDC0008，`decoded code kept from run to run: %llu parts taken
from the file`，IA_DECODE_CACHE_MIB 限容，LRU 淘汰并统计「回收后又被
重新解码」比例；自愈：连续启动未就绪自动清缓存、microG 连续未就绪
自动禁用；1.4.5 起需连续 2 次未就绪才清，防启动瞬间误清导致冷卡顿。
另有 alink-dex-cache、egl-preload 延迟加载。

### 2.5 地址空间：slots 池 + fault 补槽 vs arena 直映

【实证】slots（省地址）：`slots: a pool of %llu MiB at %p`、可有第二段、
可向宿主「借/还」地址（`ensured host VA ... %llu MiB lent in all`）；
别名映射靠 mach_vm_remap；缺页驱动补槽（`promised slots made`、
`accesses over a slot's end`、跨槽访问建 `views`、`mprotect of a
promise`）。arena（标准）：`arena: %d GiB at %p`，每进程一个 place
按 unit 划分，溢出走 far addresses，还有 8 GiB 对齐的特殊分配
（推断为 ART heap 对齐预留）。无 EVA 时请求 standard 自动降级 slots
并打日志。旧偏好已被统一引擎吸收（`single unified slots engine
active`）——slots 是现行统一引擎，usual 是其一种形态。

【推断】机制本质：省地址 = guest 地址不与宿主 1:1 直映，小池 + fault 时
remap/补槽，代价是 fault 与别名管理，收益是无 EVA 也能多开；标准 =
大连续 arena 直映，启动略快。内存治理配套：自研 LMK 按 importance
杀进程，footprint/place/线程数/slots 池四种水位触发；宿主用
os_proc_available_memory + footprint 分账（graphics/media/reusable）。

### 2.6 线程、系统调用与计量：测锁而非喊无锁

【实证】`lock-free` 字符串零命中——1.4.6 的「无锁热路径」是 release
文案口径；二进制里实际是锁的精细计量（`held a lock %.1f ms`、
hpool.lock 等待计时、死锁看门狗带源码行号）。系统调用全量计量：
`[calls] %3d: %8llu calls, %8.1f ms, %6.1f us each`、syscall µs 级
top 榜、futex 共享唤醒、epoll 单独计数、缺页/mprotect 成本基准
（fault-bench）。线程是稀缺资源：guest 线程等待时 park 并归还宿主
线程（`threads were left in a wait %llu times, and given a host
thread again %llu times`、`alink.park.starter/keeper`），线程上限有
探针（Mach gave %d of 64）。guard 页自适应放宽：热点页陷阱太多就
eased 保护换性能（IA_GUARDS_EASE）——与 1.4.6「消除 PROT_EXEC 邻页
JIT 保护风暴」对应。

【推断】多进程 AOSP 能在单 iOS 进程里跑，关键不是线程多，而是
guest 线程与宿主线程解耦：等待不占宿主线程，唤醒才重新绑定。

### 2.7 兼容工程：宿主垫片 + 环境伪造 + 可选组件按需下发

【实证】microG 是可选下载包（约 43 MB，GmsCore+FakeStore，licence
发 key + sha256 校验，禁用即释放内存）；32 位是约 110 MB 可下载的
「the 32-bit half」（app_process32、arm32jit、伪造 cpuinfo 的
thumb/vfp/neon 特性串），主包内 32 位 lib 残缺到只有占位——**主路径
纯 64 位，32 位整包外置**。WebView = 宿主 WKWebView 替身（每进程一个
web page、JS 桥、geolocation 默认拒绝、file input 拦截、TLS challenge
转交应用、用户 CA 双向生效、VPN 模式本地代理）。Binder 自研实现
（/dev/binder|hwbinder|vndbinder + 大量诊断串），服务名清单无。
环境伪造面很广：/proc 全套固定值、thermal/battery sysfs、SELinux
标签、设备型号 prop、ro.kernel.qemu；/data/adb、magisk 路径串推断为
应付 root 检测。无加固厂商名、无具体应用包名专项（ByteVC2 除外）——
兼容靠通用垫片 + 编码档位拦截，不靠逐应用黑名单【推断】。

字体/ICU 完全未裁剪【实证】：77 个字体文件 50 MB（NotoSansCJK TTC
32 MB + Emoji + Roboto + 全语种），icudt76l.dat 29 MB。仅 CJK+ICU
就 61 MB——我们打包 CJK 子集的路线在体积上明显更优，差距只在
fallback 完整性与 metrics 对齐。

## 3. 它为什么启动快、滑动流畅、播放省电（机制拆解）

### 启动快：把所有能预做的都预做了，启动时只做装配

1. **预编译 boot image**【实证】：framework + system_server 的 oat/art
   共约 170 MB 预置，zygote mmap 即用，不现场 dex2oat。对比真机冷启动
   的主要成本（framework 类加载与验证）被前置到打包期。
2. **APEX 预展开**【实证】：373 MB 已展开为目录，绕开 mount/dm-verity，
   省首次激活；.apex 只剩占位元数据。
3. **无头**【实证】：无 SystemUI/Launcher，宿主 iOS UI 管应用列表，
   AlinkHome 只做 intent 占位；不走「开机到桌面」流程，宿主直接拉目标应用。
4. **decoded-code 跨运行/跨版本缓存**【实证】：ALDC0008 缓存限容+LRU+
   自愈，升级不清（1.4.4 热加载、1.4.5 防误清），冷启动卡顿被缓存吸收；
   AOT 预翻译覆盖系统库（libc.so 称 100% 原生 AOT）。
5. **懒启动与静默**【官网】：分身/空闲进程按需唤醒，消除开机风暴与
   存储挂载抢占；egl-preload 延迟。
6. **首帧观感工程**【官网】：暖切换展开上次实时截图、冷启动毛玻璃底
   而非黑屏、消除过渡闪烁帧——「快」的一半是感知，首帧不闪白/不闪黑。

可验证点：它的启动成本主要是 mmap 预编译镜像 + 进程拉起 + 缓存命中，
与应用 dex 大小弱相关；我们翻译层冷启动成本则与 Java 框架初始化、
dex 转换、字体/资源加载强相关——差距在「预做」程度，不在 CPU。

### 滑动流畅：GPU 绘制 + 零拷贝合成 + 120 节拍 + 去同步阻塞

1. **真 HWUI/Skia GPU 绘制**【实证】：View 树命令进 RenderThread，
   图层各自成纹理，滚动只做变换合成不重绘——这是与我们 CPU 软件
   Canvas 的架构级差距（见 PERFORMANCE.md），不是参数差距。
2. **宿主零拷贝合成**【实证】：AHardwareBuffer 直绑 IOSurface，
   layer 交宿主合成，像素不回读 CPU、不二次上传；回退路径（read back）
   只作兼容。
3. **120 Hz 节拍与帧计量**【实证】：CADisplayLink 120、帧间隔分桶、
   slow-120 分项计时（gl_wait/gl_finish/sync/yuv/vdec/vcopy/guards），
   优化有仪表盘。异步 fence 优先，避免同步等待把帧时间量化。
4. **去固定延迟**【官网】：1.4.3 移除 34 ms 表面滞留与 1080p 同步
   gl.Finish()——这类「每帧固定税」对跟手感的影响大于平均 fps。
5. **热路径计量驱动**【实证】：syscall µs 榜、锁持有计时、guard 页
   自适应放宽、线程 park 复用；release 称无锁热路径，实证是测锁缩短
   临界区。触摸后 0.4 s 帧统计说明它专门优化滑动起手阶段【推断】。

### 播放省电：硬解 + 零拷贝帧池 + 不让应用选错路径 + 后台治理

1. **VideoToolbox 硬解为默认**【实证】：H.264/HEVC/AV1（门控）走 VT，
   420v/420f 输出直绑 IOSurface 进合成链，CPU 不碰像素；NEON 转换只
   出现在 release 文案，字符串无证据，推断实际靠 IOSurface/着色器，
   NEON 至多处理边角格式【未证实】。
2. **零拷贝帧池可裁剪**【实证】：帧缓存池复用、内存压力下 trim，
   session 复用与预滚恢复避免 seek/切集重建解码器。
3. **编码档位拦截**【官网+实证】：ByteVC2 三层剥档、AV1 按芯片隐藏，
   从源头杜绝私有软解——软解一集的功耗差距以倍计，这是影视场景
   功耗的第一变量，比任何渲染优化都大。
4. **音频与后台治理**【官网+实证】：500 ms 周期音频卡顿根治（定时器
   打断播放的典型病）；切后台立即释放空闲缓存与无音频会话、idle 降
   刷新、thermal 降档并把温度伪造给 guest 让应用自己降画质。
5. **内存水位分级 shed**【实证】：decoded code、translated code、
   窗口图片（240 帧未用回收）、视频帧全部可回收且统计回收后重解码率，
   避免 jetsam 前的无谓常驻。

## 4. 可迁移手法清单（对我们翻译层插件）

我们现状（2026-12-29，含核心大改在途）：Husk 翻译层 + 自写 Java 框架，
LC 插件形态约 57 MB；已落地双缓冲 present、脏带上传、120 Hz 节拍跟随、
地址分档探测、VT 420v + NEON 转换、解码背压（队列上限）、CJK 字体子集；
核心大改（GPU 图层合成、解码双纹理零拷贝）已推送待真机验证。以下按
性价比排序，难度/收益为估计。

| # | 手法 | 原理（ALink 证据） | 我们差距 | 难度 | 预期收益 | 风险 |
|---|---|---|---|---|---|---|
| 1 | 编码档位拦截 | 应用层剥 ByteVC2/私有软解档位、AV1 按芯片门控广告，逼应用走 VT 硬解【官网+实证】 | MediaCodec 能力广告未按芯片裁剪；字节系应用可能选私有软解 | 中 | 播放功耗降倍级、发热大降 | 拦截点随应用版本变，需多入口；误剥导致无档位可选 |
| 2 | 解码帧池 + session 复用 | 零拷贝帧缓存池、压力下 trim、session 复用/预滚恢复【实证】 | 420v 已落地但帧池/复用未系统化，seek/切集重建 | 中 | 播放内存峰值降、切集/拖动更顺 | 帧生命周期与 Surface 区域跟踪复杂 |
| 3 | 跨升级缓存保留 + 防误清 | ALDC 缓存跨版本热加载，连续 2 次未就绪才清【官网+实证】 | 转换/dex/shader 缓存随插件升级与证书轮换易失效 | 低-中 | 冷启动与升级后首开卡顿大降 | 缓存污染需版本键+自愈；LC 容器目录约束 |
| 4 | 帧计量仪表盘 | 帧间隔分桶、slow-120 分项计时、触摸后 0.4 s 统计【实证】 | 只有 fps 显示，无帧时间分布与分项归因 | 低 | 后续所有优化可验证，避免盲改 | 采样本身开销需控制 |
| 5 | 去固定延迟税 | 移除 34 ms 表面滞留、同步 gl.Finish、渲染线程无谓阻塞【官网】 | present/上传路径可能有同类同步等待未排查 | 低-中 | 跟手感、滚动帧间隔量化改善 | 异步化引入撕裂/帧序问题需 fence 管理 |
| 6 | idle/thermal 自适应 | 空闲降刷新、温控降档、后台立即释放缓存与音频会话【实证+官网】 | 静止画面节拍与后台行为未系统治理 | 低 | 待机/后台功耗、发热降 | 降档过激导致动画变速，需实测阈值 |
| 7 | 首帧观感工程 | 暖恢复展开实时截图、冷启动非黑底、消除过渡闪烁帧【官网】 | 退出重开黑屏刚修，首帧/切换闪烁未系统处理 | 低 | 感知启动速度、观感 | 截图缓存的内存与隐私（内容残留） |
| 8 | 内存水位分级 shed + 分账 | footprint 分账（graphics/media/reusable）、多水位触发回收与 LMK【实证】 | 只有解码队列上限，无全局水位管理 | 中 | jetsam 闪退降、省地址档稳定性 | 回收后重建成本；误杀前台 |
| 9 | 设置面极简 + 自动档位 | 性能只暴露 Run faster 与地址模式，其余全自动【实证】 | 渲染 scale/fps 等开关偏多，用户需调参 | 低 | 产品体验、减少误配 | 自动策略需足够可靠才敢藏开关 |
| 10 | 极小厂商服务 stub | AlinkMiPush 8.6 KB 止住推送缺失的重试/崩溃【实证】 | GMS/厂商推送缺失时应用行为未治理 | 低-中 | 兼容、后台耗电降 | stub 语义要够真，否则应用走更差路径 |
| 11 | WebView 兼容清单化 | WKWebView 替身 + 逐项修 JS 桥/UA/CORS/弹窗/键盘【实证+官网】 | WebView 登录/活动页是影视应用高频坑 | 中-高 | 登录/支付/活动页可用性 | WKWebView 与安卓 WebView 语义差长期维护 |
| 12 | 线程 park 复用思想 | guest 线程等待归还宿主线程，唤醒再绑定【实证】 | 翻译层线程模型与宿主线程 1:1 为主 | 高 | 多线程应用功耗/调度 | 架构级改造，收益不确定，先计量再议 |
| 13 | 32 位整包外置 | 110 MB 下载包、主包纯 64 位、未装优雅降级【实证】 | 已留插件接口，未做实现 | 高 | 兼容面 | 目标影视应用多为 64 位，优先级低（已决策） |

优先序建议：1 → 4 → 3 → 5/6/7（低难度打包）→ 2 → 8 → 10/11。
其中 4（计量）应最先做，否则 1/5 的收益无法验证。

## 5. 完整系统独有、抄不了的

- **真 HWUI/Skia + SurfaceFlinger 语义**：流畅根源，但等价于带完整
  AOSP（rootfs 1.19 GB、IPA 553 MB），与 LC 插件 57 MB 定位冲突，
  用户已否决。我们的对应解是 GPU 图层合成子集（核心大改在途），
  只能逼近不能等同。
- **真 framework/services/Binder 生态**：Settings、microG、权限系统、
  分身多用户——兼容性来自真系统，翻译层只能逐 API 补。
- **AOT 预翻译全系统库 + decoded-code 引擎**：它的执行层是自研
  指令级翻译（units/parts/fragments），与 Husk 的 API/ABI 翻译是
  不同物种；可学缓存策略，不可学实现。
- **slots 地址虚拟化**：fault 补槽 + mach_vm_remap 别名是为多进程
  AOSP 设计的；我们单进程翻译层用地址预算管理即可，不需要同等机制。
- **TrollStore JIT 档**：用户 iOS 27 无 TrollStore；且它在 iOS 26+
  本就关 JIT。我们的 JIT-less 不是短板项。
- **体积换兼容的全部死重**：重复 .so 64 MB、双 AV1 软解、AV1 软编码、
  全语种字体+ICU 61 MB、无用 APEX——反面教材，插件形态必须反向裁剪。

## 6. 来源

- 官网中文页：https://alinkgram.com/zh/apps/plus/
- 官网英文页：https://alinkgram.com/apps/plus/
- GitHub 仓库与 Releases：https://github.com/pcgger/alink-apps-plus
  （https://github.com/pcgger/alink-apps-plus/releases）
- 作者署名版本文：https://alinkgram.hashnode.dev/york-community-theatre-checks-its-own-android-cue-sheet-app-on-an-ipad-alink-apps-1-2-10-landscape-display-camera-and-install-options
- 本地黑盒材料：`~/workspace/projects/lc-android/alink/list.txt`、
  `~/workspace/projects/lc-android/alink/strings.txt`（v1.4.6 Build 348）
- 既有结论：ALINK-ANDARIUM.md、CORE-REWORK.md、PERFORMANCE.md、
  ENGINE-ROADMAP.md（同目录）

未证实/找不到：120 Hz 官方宣称与启动秒数、帧率/功耗实测、省地址预留
算法细节、NEON 帧转换的实际路径、1.1.x–1.3.2 逐版 changelog 原文、
TrollStore 是否仍需手动 Open with JIT、iOS 27 上 Run faster 是否可用。
