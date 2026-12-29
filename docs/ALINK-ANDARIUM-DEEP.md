# ALink Apps+ 与 Andarium 深入学习汇总（2026-12-29 夜）

三份分报告：`research-alink.md`（361 行）、`research-andarium.md`（136 行）、
`research-our-gaps.md`（364 行）。本文是合并结论与优化路线，供拍板。
方法：官网/官方仓库/更新日志核实 + ALink 本地黑盒材料（文件清单/字符串）结构分析
+ 我们引擎源码盘点。只学架构与手法，不复制闭源代码/资源。

## 一句话结论

两个项目流畅的根源相同：真 HWUI/Skia GPU 绘制 + SurfaceFlinger 图层合成 +
图形命令全程走 GPU、零像素回读。差距不在 CPU——Andarium 的应用代码甚至是
解释执行的，ALink 在用户设备档位（iOS 27、免费签名）也没有 JIT、也进省地址档。
**我们的 JIT-less 和免费签名不先天吃亏，吃亏的是 UI 绘制与合成这一层。**
这对翻译层路线是利好：把绘制/合成/呈现做对，影视场景可以逼近，不必换完整系统。

## ALink Apps+ 学到的（闭源，完整 AOSP + 薄 HAL）

- 架构本质：完整 AOSP rootfs（约 1.19 GB）+ 极薄的自研 HAL shim（composer/codec2
  服务各约 241 KB）+ 420 MB 主二进制。边界划分最值得学：Android 侧只做接口兼容面，
  GPU 合成、解码、WebView、传感器全转 iOS 宿主原生能力。
- 图形：真 HWUI + AHardwareBuffer 直绑 IOSurface 宿主合成；ANGLE 借系统 WebKit 的，
  无自研 Metal 合成器，Vulkan 基本缺席——验证了我们现有 ANGLE 路线没走错。
- 运行时：AOT 预翻译 + decoded-code 跨运行缓存 + fragment 解释；省地址是默认档
  （"Automatic: Fewer addresses"，slots 池 + fault 补槽），标准档只是启动略快。
- 启动快：预编译 boot image + APEX 预展开 + 无 SystemUI/Launcher 无头 +
  缓存跨版本热加载防误清 + 分身懒启动 + 首帧观感工程（截图/毛玻璃）。
- 滑动流畅：GPU 图层合成 + 零拷贝 + 内部 120 Hz 节拍与帧间隔分桶计量 +
  去掉固定滞留/glFinish 同步税。「lock-free」是文案，实证是锁计量缩短临界区。
- 播放省电：VideoToolbox 硬解 420v 零拷贝帧池（压力可裁剪、session 复用）+
  **编码档位拦截**（剥掉 ByteVC2/私有软解档位、AV1 按芯片门控，逼应用走硬解，
  它连续三版投入，功耗以倍计）+ 后台/idle/thermal 治理。
- 抄不了：真 HWUI/SurfaceFlinger、真 framework/Binder 生态、指令级 AOT 引擎、
  slots 地址虚拟化、靠体积换兼容的死重；DRM/Widevine 它也是空白。

## Andarium 学到的（开源 imxieyi/Kernarium，GPL-2.0-or-later）

- 身份核实：最新 1.4 build 27（2026-12-26），IPA 1.29 GB，iOS 26+/A14·M1 起，
  官方支持装进 LiveContainer。Linux 6.18 内核以 UML 编译为原生 arm64，
  客人是完整 LineageOS 24 / Android 17；客人代码靠 gadget 解释器多核 +
  系统库 AOT 重写 + 可选 JIT。
- 图形路径纠正旧说法：客人 GLES 走 Virgl、Vulkan 走 Venus，经 Virtio-GPU 后
  宿主 Zink over KosmicKrisp 到 Metal；不是直连 KosmicKrisp，更不是 MoltenVK。
- AOT 只覆盖系统库 + boot oat，不覆盖应用代码；Increased Memory Limit 是必需、
  Extended Virtual Addressing 可选；120 Hz 默认关、热分级降帧、低电量压 60；
  后台有暂停/媒体续播/PiP 三模式；AV1 仍软解、HDR 按 SDR（不如 ALink）。
- 最值得学的呈现手法：**主动丢帧保节拍**（scanout 纹理忙就保持上一帧、
  等 GPU 最多约一帧、超时丢弃不回读）；shader 预热 + 有界缓存；
  统一内存预算账本（拒绝以可恢复错误返回、critical 才渐进回收）；
  后台/空闲分级 + 热降帧阶梯（120→60→30）。

## 我们自己的现状（差距盘点）

核心大改已进源码（GPU 图层、420v 视频层、字体级联、地址分档、会话重置），
Build #23 待真机验证。我们已从「整帧搬运」走到「CPU 光栅 + GPU 合成」半程，
瓶颈转移到重绘、上传与锁：

1. 无失效粒度：脏矩形被丢弃，每帧整棵 View 树全量 CPU 重绘——与真 HWUI
   display list 的根本差距。
2. 合成正确性半成品：图层 Z 序写死在 UI 位图之上（弹层穿透）、纹理淘汰判定
   不一致会让图层静默消失、超 64 层丢弃、部分裁剪/圆角回退 CPU、
   图层更新整张 memcpy + 重传、合成全程持锁。
3. 视频还不是真零拷贝：420v 平面仍经 glTexSubImage2D 上传（1080p 约 3 MB/帧），
   全局单视频层、矩形靠快照——滚动错位/上下闪是结构性的。
4. 字体构建脚本在下载完整 OTF 而非注释说的 4 MB 子集，仓库子集没用上。

## 合并后的优化优先级（学习成果 × 我们的 backlog）

先有尺子、再修正确性、然后攻体感、最后长稳：

1. **帧计量仪表盘**（学 ALink 分桶计量）：帧间隔分桶 + slow 帧分项计时
   （gl_wait/finish/sync/yuv/vdec/vcopy）+ 图层命中率。难度低，后续一切验收前提。
2. **合成正确性修复包**：Z 序、图层消失、超限回退、字体子集修正。
3. **呈现丢帧保节拍**（学 Andarium）：慢帧不拖节拍、保持上一帧、超时丢弃，
   直接治闪烁与掉档观感。
4. **编码档位拦截**（学 ALink，收益最大的一项）：剥私有软解档位、AV1 门控，
   逼字节系/国产影视应用走 VideoToolbox 硬解，功耗以倍计。
5. **脏区重绘 + 图层命中率提升**：只重绘变化子树，部分裁剪/圆角进 GPU 路径。
6. **视频真零拷贝**：CVOpenGLESTextureCache/IOSurface 直绑 + 解码帧池与
   session 复用（学 ALink）+ 多视频层几何跟随。
7. **空闲/thermal/后台治理打包**（两家共同手法）：空闲静默、热降帧阶梯、
   后台释放缓存与音频会话、去固定延迟税。
8. **内存预算账本 + 跨升级缓存保留**（学 Andarium 账本 + ALink 防误清）：
   省地址档全量化、转换/dex/shader 缓存跨插件升级热加载。

## 建议的三个里程碑（可独立验证）

- **里程碑一：合成可信 + 可测**（计量仪表盘 + 合成正确性 + 字体子集）
  ——先知道帧花在哪、图层不再穿透/消失。
- **里程碑二：滚动与播放体感**（丢帧保节拍 + 编码档位拦截 + 脏区/命中率 +
  视频真零拷贝）——fps、闪烁、功耗的体感跃升。
- **里程碑三：长稳与冷启动**（内存账本 + 位图池 + 冷启动/重开稳定性 +
  空闲功耗）——不闪退、不烫、开得快。

不学：完整系统路线（体积/启动/功耗与 LC 插件直装定位冲突）、Linux 模式、
microG 全兼容工程、闭源实现细节复刻。32 位维持只留接口、后续独立插件。
