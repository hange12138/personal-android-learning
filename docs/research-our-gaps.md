# 我们引擎的差距盘点与优化 Backlog（对 ALink Apps+ / Andarium）

日期：2026-12-29。范围：只盘点我们自己这边（Husk 翻译层 + LiveContainer 插件形态），
不改源码、不触发构建。用户约束：iPhone 15 Pro Max / iOS 27.3.1，免费 Apple ID 自签
（无 Extended Virtual Addressing、无 Increased Memory Limit），影视类 APK 优先
（红果短剧、番茄小说、芒果视频、动漫共和国），流畅度与功耗优先，32 位只留接口，
插件放 LC 文件夹、体积可适当变大。

证据来源：`docs/PERFORMANCE.md`、`ENGINE-ROADMAP.md`、`CORE-REWORK.md`、
`ALINK-ANDARIUM.md`、`PLUGIN-32BIT.md`，以及 `husk-src/src/` 当前源码逐项核对。
**重要前提：核心大改（GPU 图层、420v 零拷贝、字体、地址分档、会话重置）已写进
源码，但 Build #23 尚在验证、未真机确认。** 下文「已落地」= 代码在树里，
不等于真机已证明有效；凡属此类均标注「待真机验证」。

## 0. 一句话现状

我们已经从「CPU 整帧位图 + 整帧搬运」走到了「CPU 光栅化 + GPU 图层/视频合成」
的半程：图层与视频可以绕开 CPU 屏幕位图，但**内容本身仍由 CoreGraphics 在 CPU
逐条光栅化、整棵 View 树每帧全量重绘**，这与 ALink/Andarium 的真 HWUI
（display list + Skia GPU 光栅 + SurfaceFlinger 合成）差的正是这一层。
瓶颈已从「搬运」转移到「重绘 + 上传 + 锁」。

## 1. 各维度现状与瓶颈证据

### 1.1 渲染（Java View / Compose 绘制）

- 已落地：双/三缓冲 present 借用指针、去整帧 memcpy
  （`java-framework/src/husk/ViewRoot.java` drawAll 三张屏幕位图轮换 +
  `Gfx.awaitReusable`；`translation-layer-next/husk-tl-dvm-graphics.c` G_present）。
- 已落地：脏行带上传 + 相同帧零上传，变化过半屏时整帧上传且跳过 shadow 拷贝
  （`husk-tl-dvm-android.c` ov_upload）。代价：每帧先 memcmp 全帧找脏带，
  shadow 本身是一张全屏 CPU 拷贝（1.5x 约 3.6 MB、2x 约 6.4 MB 常驻）。
- 已落地：帧节拍跟随宿主刷新率（`Choreographer.java` 读 TL_REFRESH_HZ；
  `husk-tl-dvm-android.c` tl_vsync_ns）。但节拍是 Handler postDelayed +
  渲染线程 nanosleep 的软件节拍，不是 CADisplayLink/VSYNC 对齐，
  相位漂移与触控采样未对齐，120Hz 下帧间隔抖动仍在。
- **瓶颈 1（最大）：无失效粒度。** `ViewRoot.invalidateChild/invalidateChildInParent`
  直接丢弃脏矩形、只 scheduleFrame；drawAll 每帧 eraseColor(0) 后整棵树全量重绘。
  真安卓靠 HWUI display list + 脏区只重录变化节点；我们滚动一帧 =
  全树 layout 检查 + 全部可见项 CPU 光栅化。列表越长、图片越多越明显。
- **瓶颈 2：Canvas 是 CoreGraphics 软件光栅**（husk-tl-dvm-graphics.c 约 1634 行，
  CGBitmapContext 预乘 RGBA）。drawBitmap/drawText/drawPath 逐条 CPU 执行，
  saveLayer 走 CGContextBeginTransparencyLayer（离屏位图），颜色过滤/阴影再套一层。
  `Canvas.isHardwareAccelerated()=false`、`View.isHardwareAccelerated()=false`，
  只有 RecordingCanvas 谎报 true 以便 Compose 用 RenderNode。
- 瓶颈 3：图片路径无纹理缓存。海报图每次 drawBitmap 都从 CPU 位图缩放采样进
  屏幕位图；BitmapFactory 解码（inSampleSize 已支持）后无引擎侧 LRU，
  全靠应用自己的图片库缓存，缓存未命中即主线程解码+缩放。

### 1.2 合成（图层）

- 已落地（待真机验证）：RenderNode GPU 图层。Java 侧
  `android/graphics/RenderNode.java` huskDraw 对「平移/缩放、无旋转/裁剪/特效、
  且被父裁剪完全包含」的节点走 `Gfx.layerQueue(id, bitmap, generation, rect, alpha)`；
  原生侧 `husk-tl-dvm-android.c` tl_layer_* + layers_draw 按 id+gen 缓存纹理，
  滚动只移 quad。TL_NO_GPU_LAYERS 可关，方便 A/B。
- 半成品/风险：
  1. **Z 序写死**：渲染循环顺序是 app GL → 视频 → UI 位图 → 图层
     （gl_main 尾部）。图层永远压在 UI 位图之上，与 View 树真实层级无关：
     本应被对话框/底栏盖住的图层会穿透上来；图层之间的先后只靠队列顺序。
     这是当前合成正确性的头号隐患，影视应用的弹层/选集面板最容易踩。
  2. **图层内容变更仍是整张拷贝+整张重传**：tl_layer_queue 在 generation 变化时
     malloc+memcpy 整张位图，layers_draw 用 glTexImage2D 整张重建纹理
     （非 texSubImage 部分更新）。Compose 动画每帧改内容的图层等于每帧
     「CPU 光栅 + memcpy + 全量上传」，比旧路径还多一次拷贝。
  3. **缓存判定与淘汰不一致**：queue 时只查「已提交帧」里有无同 id+gen，
     纹理缓存却按 600 帧未用淘汰；纹理被淘汰而 gen 未变时 Java 不再送像素，
     layers_draw 直接 continue，图层会静默消失到内容下次变化为止。
  4. **锁粒度**：layers_draw 全程持有 LY.lk 做 GL 上传与绘制，
     UI 线程的 layerBegin/queue/commit 会被堵；ov_upload 同理在帧锁内。
     这是帧时间尖峰（jank）来源之一。
  5. 上限 MAX_LAYERS=64 且无字节预算：64 张大图层纹理 + 位图本体双份驻留，
     免费签名内存上限下是 jetsam 风险；超限图层静默丢弃（回退也不做，
     Java 侧已 return，画面缺块）。
  6. 条件苛刻：旋转、clipRect、clipToOutline、RenderEffect、动画矩阵、
     被视口部分裁剪（滚动中进出屏的列表项恰是常态）全部回退 CPU 位图路径。
     即滚动列表的边缘项与带圆角裁剪的卡片大概率不在 GPU 路径上。

### 1.3 解码（视频）

- 已落地（待真机验证）：420v 零拷贝主路径。VT 输出
  kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange（husk-tl-dvm-media.c），
  MediaCodec.release → presentFrame 把 CVPixelBuffer 交合成器，
  Y/UV 双纹理 + shader 做 BT.601/709 limited-range 转换（video_draw）。
  回退路径是 vImage NEON 420v→RGBA 进 Bitmap 再 drawBitmap。
- 背压已落地：Java 侧 MAX_OUTSTANDING 8（省地址档 4），原生帧队列 24（省地址 12），
  REORDER=4。果多此前 jetsam 的根因（输出无上限堆积）已堵。
- 半成品/风险：
  1. **还不是真零拷贝**：Y/UV 平面仍经 glTexSubImage2D 从 CPU 内存上传
     （plane_upload，stride 不齐时逐行上传）。真零拷贝要 CVOpenGLESTextureCache /
     IOSurface 直绑纹理，省掉每帧约 3 MB（1080p 420v）的上传与功耗。
     ALink 宣传的「420v 零拷贝」大概率是后者。
  2. **单视频层**：全局只有一个 video_layer。画中画、双路预览、列表内多路
     静音预览（红果/芒果信息流常见）只能显示一路，其余回退 Bitmap 或被覆盖。
  3. **矩形靠 release 时刻的 getLocationOnScreen 快照**：滚动/动画中 SurfaceView
     移动时视频矩形不跟随（要等下一帧 release），且与 UI 位图不在同一帧提交，
     是「上下闪/错位一帧」的结构性来源。真 SurfaceFlinger 是图层几何与
     内容同帧原子提交。
  4. 格式覆盖：仅 H.264/HEVC + AAC/MP3（kind_of）。无 AV1（15 Pro Max 的 VT
     支持 AV1 硬解，ALink 已用）、无 VP9/Opus/FLAC 软解回退、无编码器、
     无 DRM（Widevine 内容明确不可播，只能提示）。
  5. 同步解码在 queue 线程执行，VT 回调排序后交付；seek/flush、分辨率切换、
     HDR（10-bit 输出被压到 8-bit 420v）均未处理，色调映射缺失。
  6. 音画同步靠应用自己（ExoPlayer 时钟），引擎不提供 vsync 对齐的
     renderTimestamp（release 的 whenNs 被忽略），高帧率内容易抖。

### 1.4 字体

- 已落地（待真机验证）：字体平滑开启（bm_new 里 SetShouldSmoothFonts，
  此前发虚的主因）；级联优先打包 Noto Sans CJK SC、回退 PingFang SC 按字重选；
  Roboto 变量字体 wght 轴；sized 字体 512 槽缓存。
- 半成品/风险：
  1. **构建脚本与注释不一致**：build-engine.sh 注释说打包 ~4 MB 子集，
     实际 curl 下载 googlefonts 的完整 NotoSansCJKsc OTF（单文件十几 MB 级），
     仓库 engine/fonts/ 里 1.9+2.0 MB 的子集反而没被用上。插件体积与
     首次字体加载（mmap/解析大 OTF）都受影响；且下载地址已 404 过一次（Build #21）。
  2. 只有 Regular/Bold 两档：Medium(500)/Light(300) 的中文回退 PingFang 对应字重，
     与 Noto 字形混排时粗细/字面不一致；斜体靠合成 trait，中文斜体基本无效。
  3. 无字形/整行缓存：make_line 每条 drawText 都新建 CTLine 排版，
     txMeasure/txWidths 同样重复排版。小说阅读（番茄）与列表滚动的文本量下，
     这是可测的 CPU 热点。
  4. metrics 与安卓不完全对齐：行高、ascent/descent、hinting 缺失
     （CoreText 无安卓式 hinting），小字号清晰度与换行位置可能与真机不同；
     emoji/生僻字级联只有一档，缺字时是豆腐块还是回退未验证。

### 1.5 内存 / 地址空间

- 已落地：16 GiB mmap 探测区分标准/省地址档（husk-tl-bionic-io.c
  tl_mm_address_space_short），省地址档解码队列减半、启动日志明示模式
  （husk-tl-unity-app.c husk_java_launch）。用户免费签名必落省地址档。
- 半成品/风险：
  1. **分档只调了两个队列**。位图池、图层纹理、图片缓存、渲染 scale 默认值、
     AOT 转换并发都未按档位调；ALink 省地址档是全引擎预算管理。
  2. 无内存压力响应：onTrimMemory/onLowMemory 只有空实现与回调注册，
     宿主内存警告没有接到引擎；jetsam 前不主动回收图层纹理/shadow/位图。
     os_proc_available_memory 只用于日志与个别查询，未做预算闸门。
  3. 常驻大户：三张屏幕位图 + overlay shadow + 图层位图与纹理双份 +
     RenderNode 位图（每节点一张）+ 解码队列（省地址 12 帧 420v 约 36 MB）。
     1.5x 下单张屏幕位图约 3.6 MB，这一堆在免费签名上限里占比不小。
  4. Bitmap 无池化：bm_new 每次 calloc 全帧清零，RenderNode 尺寸变化即
     recycle+新建（Compose 动画高频），分配器抖动与清零成本都在主线程。
  5. 单进程运行：引擎崩溃/ jetsam 带走整个 LC；LiveProcess 独立进程
     仍是路线图设想，未落地。

### 1.6 启动 / 冷启动

- 已落地：AOT 转换缓存（husk-tl-aot.c 按 so 哈希命名 dylib，命中跳过转换）、
  会话重置多点（AppRunner.resetSession、ViewRoot.huskResetSession、
  Choreographer.huskReset、tl_compositor_reset、tl_ld_reset_session），
  退出重开黑屏的主因（单例残留）已针对性修，待真机回归。
- 半成品/风险：
  1. 证书轮换（免费 ID 7 天重签）后 AOT 缓存签名失效，首次启动要全量重转换，
     无预热/后台预转换，冷启动尖峰落在用户点开应用时。
  2. 无启动阶段计时与首帧优化：首帧前无占位图保持、过渡帧去闪未做
     （ALink 专门处理打开过渡闪烁帧）；引擎/dex/字体都是懒加载串行。
  3. 会话重置是「逐个单例打补丁」式：新加的全局状态（图层纹理缓存
     g_layer_tex、视频层、字体缓存、sized cache）不在重置清单的统一管理下，
     退出重开/切换应用仍可能残留旧纹理、旧矩形、旧字体句柄。
     g_layer_tex 甚至跨会话保留 id→纹理映射，新会话同 id 图层可能串图。

### 1.7 功耗 / 空闲

- 已落地：静止帧零上传（ov_upload 相同帧直接返回）、无新帧不 swap
  （gl_main 仅 fresh 时合成）、Choreographer 无回调不排帧。
- 半成品/风险：
  1. **渲染线程 120Hz 空转唤醒**：gl_main 每 vsync 周期醒来检查 seq 再 nanosleep，
     静止画面也是每秒 120 次唤醒；暂停时 20ms 轮询。应改条件变量/事件驱动，
     无新帧时真正挂起（ALink 的空闲静默）。
  2. 120Hz 节拍无条件开启：静止/阅读场景（番茄小说）也按 120 排帧检查，
     ProMotion 本可降到低刷新；引擎未做「内容帧率自适应」
     （视频 24/30fps 时 UI 节拍降档、阅读静止降档）。
  3. CPU 光栅化本身是功耗大头：滚动时主线程满载 + 上传 + 合成三线齐动，
     无帧时间预算管理（超预算自动降 scale/跳过非关键动画）。
  4. 无功耗遥测：fps 有显示，但帧时间分布、主线程/渲染线程 CPU、
     上传字节数、图层命中率都没有计数，优化无法量化验收。

## 2. 与完整系统路线（ALink / Andarium）的架构差距

| 维度 | ALink / Andarium | 我们 | 能否靠翻译层逼近 |
|---|---|---|---|
| UI 绘制 | 真 HWUI + Skia Ganesh/Graphite GPU 光栅，display list | CoreGraphics CPU 光栅，全树重绘 | 部分：图层化+缓存可逼近滚动体感；逐命令 GPU 化是月级工程（见 backlog 末项） |
| 合成 | SurfaceFlinger：图层树、几何/内容原子提交、硬件合成器 | 自研三段式（视频/UI/图层写死顺序） | 能：补 Z 序与原子提交后，影视场景可接近 |
| 视频 | codec2+VT，420v/IOSurface 零拷贝，多路 | VT 单路，平面上传 | 能：IOSurface 直绑 + 多视频层是明确工程 |
| 字体 | 真字体栈 + Noto CJK 全字重 + ICU | CoreText + 两档 Noto + PingFang 回退 | 能：补字重、子集化、行缓存后差距很小 |
| 内存/地址 | 省地址全引擎预算、空闲静默、温控阈值 | 分档探测 + 两处队列减半 | 能：预算化与压力回收可做，权限天花板不变 |
| 兼容 | 真 framework/services/Binder/microG | 自写框架子集，逐 API 补 | 天花板：加固、DRM、强校验应用补不动 |
| 启动 | 完整系统常驻/镜像加载，慢但稳 | 秒开、单进程 | 我们占优，保持 |
| 体积 | 553 MB–1.5 GB | 插件 57 MB 量级 | 我们占优，字体全量包会侵蚀此项 |
| 32 位 | ALink 可选下载包、Andarium 完整系统 | 接口预留（PLUGIN-32BIT.md） | 暂缓，用户已定 |

**天花板（翻译层内无解或不值得）**：Widevine/强加固/设备风控类应用；
真 HWUI 的逐命令 GPU 光栅与 RenderEffect 全集；系统服务级多任务/分身；
免费签名的地址空间与内存上限本身（只能省着用，不能变大）。

**可逼近且值得**：滚动的图层化命中率、视频零拷贝与多路、字体观感、
空闲功耗、冷启动与重开稳定性——这些恰是影视场景的体感主体，
不需要完整系统也能拿到大部分收益。

## 3. 优化 Backlog（按性价比排序）

工作量量级：S=半天内，M=1–3 天，L=1–2 周，XL=月级。收益为预期量级，
须以真机指标验收（每条写明）。

### B1. 合成正确性修复包（Z 序、图层消失、超限回退）
- 原理：图层按 View 树绘制顺序与 UI 位图交错提交（或至少分三段：
  视频下层图层 → UI → 上层图层，由 Java 侧按窗口/层级标记）；
  纹理淘汰与 queue 缓存判定统一到同一份缓存表；超 64 层时回退 CPU 路径
  而非丢弃。
- 范围：RenderNode.java、Gfx.java、husk-tl-dvm-android.c（tl_layer_*/layers_draw/gl_main）、
  ViewRoot.java（drawAll 分段）。
- 难度：中。工作量：M。依赖：无（Build #23 真机先暴露问题再改更准）。
- 收益：消除弹层穿透/图层消失类花屏，兼容与观感，非 fps。
- 验证：红果/芒果打开选集面板、评论弹层、底栏切换，图层不穿透不消失；
  TL_NO_GPU_LAYERS 开关 A/B 画面一致。

### B2. 帧时间与命中率遥测（先有尺子）
- 原理：引擎内计数：主线程绘制耗时、上传字节、图层命中/回退数、
  视频上传耗时、帧间隔直方图；宿主 fps 显示旁加一行小字或日志每 5 秒汇总。
- 范围：husk-tl-dvm-android.c、ViewRoot.java、MediaCodec.java（已有 TRACE 雏形）、
  宿主 overlay 显示。
- 难度：低。工作量：S–M。依赖：无，后续所有条目的验收前提。
- 收益：不直接提速，但避免盲目优化与回归。
- 验证：滚动/播放/阅读三场景日志能读出帧时间 p50/p95 与图层命中率。

### B3. 失效粒度：脏区重绘（只重绘变化的 View 子树）
- 原理：invalidateChild 保留脏矩形并向上合并，drawAll 只对脏区 clip 后重绘，
  屏幕位图不清全屏；与 ov_upload 脏带对齐后上传也只走脏区。
- 范围：View.java、ViewRoot.java、Canvas.java（clip）、graphics.c（present 脏区可选）。
- 难度：中高（透明背景、图层、窗口叠加的正确性）。工作量：L。
- 依赖：B1（Z 序）、B2（验收）。
- 收益：局部动画/键盘/弹幕场景 CPU 降 30–70%；全屏滚动收益小（脏区即全屏）。
- 功耗：静止与局部更新场景明显。
- 验证：番茄阅读翻页、芒果弹幕、键盘弹出时帧时间与 CPU 占用对比。

### B4. 图层命中率提升：部分裁剪与圆角卡片进 GPU 路径
- 原理：layers_draw 支持 scissor 裁剪（部分出屏的列表项）、
  圆角矩形 clip 用 shader SDF 或模板；旋转图层用顶点变换而非回退。
- 范围：RenderNode.java（放宽条件）、husk-tl-dvm-android.c（layers_draw shader/viewport/scissor）。
- 难度：中。工作量：M。依赖：B1。
- 收益：滚动列表边缘项与卡片不再 CPU 重绘，滚动 fps 与跟手感主收益项之一。
- 验证：红果信息流快速滑动 fps p95、图层命中率（B2 计数）。

### B5. 图层内容更新去拷贝：借用像素 + texSubImage
- 原理：generation 变化时不 malloc/memcpy 整张，改为借用位图指针 +
  awaitReusable 式栅栏，纹理同尺寸时 texSubImage2D 更新；
  配合 B3 脏区只上传变化行带。
- 范围：husk-tl-dvm-android.c（tl_layer_queue/layers_draw）、graphics.c（栅栏）、
  RenderNode.java（生命周期）。
- 难度：中高（跨线程生命周期）。工作量：M。依赖：B1、B2。
- 收益：内容动画图层（进度条、倒计时、直播角标）CPU 与带宽降一档；
  内存少一份图层拷贝。
- 验证：播放页进度/弹幕动画帧时间；内存 footprint 对比。

### B6. 视频真零拷贝：CVOpenGLESTextureCache / IOSurface 直绑
- 原理：420v 平面以 IOSurface 纹理直绑 ANGLE/Metal，免 glTexSubImage2D 上传；
  失败时回退现有 plane_upload。
- 范围：husk-tl-dvm-android.c（video_draw/video_gl）、media.c（pixel buffer 属性）。
- 难度：中高（ANGLE 与 CV 纹理缓存互操作需实测）。工作量：M–L。依赖：B2。
- 收益：1080p 播放每帧省约 3 MB 上传，功耗与发热下降，播放 fps 更稳；
  上下闪的上传抖动一并减少。
- 验证：芒果/红果 1080p 播放 10 分钟：电量消耗、机身温度体感、掉帧计数、
  TL_MEDIA_TRACE 的 draw 耗时。

### B7. 多视频层 + 几何跟随（SurfaceView 矩形同帧提交）
- 原理：video_layer 改为按 Surface 标识的数组（上限 4 路，省地址 2 路）；
  矩形由 ViewRoot 每帧布局时统一提交，与 UI/图层同帧原子合成，
  不再靠 release 快照。
- 范围：MediaCodec.java、ViewRoot.java、husk-tl-dvm-media.c、husk-tl-dvm-android.c。
- 难度：中高。工作量：L。依赖：B1、B6 可并行设计。
- 收益：信息流多路预览、画中画可用；滚动中视频不错位不闪。
- 验证：红果信息流滑动时视频位置跟随、无上下闪；小窗播放切换。

### B8. 空闲静默与自适应节拍（功耗包）
- 原理：渲染线程改条件变量等待（新帧/视频/图层 seq 变化才醒）；
  内容帧率自适应：静止阅读降到 30/10Hz 检查、24/30fps 视频时 UI 节拍降档、
  触控/动画时恢复 120Hz。
- 范围：husk-tl-dvm-android.c（gl_main）、Choreographer.java、宿主刷新率传入。
- 难度：中。工作量：M。依赖：B2（功耗对比）。
- 收益：空闲与阅读功耗明显下降，ProMotion 不再被软件节拍拖住；
  不伤滚动跟手（触控即升档）。
- 验证：番茄静止阅读 10 分钟电量与唤醒次数；滚动时 fps 不降。

### B9. 字体包修正 + 字重补齐 + 整行缓存
- 原理：build-engine.sh 改用仓库内子集字体（或构建时子集化并校验哈希，
  去掉裸 curl 全量 OTF）；补 Medium/Light 子集；make_line 结果按
  (文本,字号,字重,宽度) LRU 缓存，txMeasure 共用。
- 范围：scripts/build-engine.sh、engine/fonts/、husk-tl-dvm-graphics.c。
- 难度：低–中。工作量：S–M。依赖：无。
- 收益：插件体积降十几 MB 级、字体加载更快、字重混排一致；
  文本密集场景 CPU 降。
- 验证：番茄正文/红果标题粗细对比截图；插件 zip 大小；列表滚动帧时间。

### B10. 内存预算与压力回收（省地址档全量化）
- 原理：按档位给图层纹理、位图池、图片缓存、shadow 设字节预算；
  宿主内存警告 → 引擎回收图层纹理/shadow/非活跃位图并通知应用
  onTrimMemory；os_proc_available_memory 做分配闸门，超限先回收再分配。
- 范围：husk-tl-dvm-android.c、graphics.c、ViewRoot.java、Application.java、
  宿主内存警告转发。
- 难度：中。工作量：M–L。依赖：B1、B5。
- 收益：jetsam 率下降，长时播放/多应用切换稳定性；免费签名下最值钱的保险。
- 验证：连续切换 4 个目标应用、1080p 播放 30 分钟不闪退；footprint 日志。

### B11. 位图池与 RenderNode 位图复用
- 原理：bm_new/bm_free 走尺寸分档池（省地址档池上限更小），
  避免 calloc 清零与分配抖动；RenderNode 尺寸微变时复用大一号位图+裁剪。
- 范围：graphics.c、RenderNode.java、Bitmap.java。
- 难度：中。工作量：M。依赖：B10（预算统一）。
- 收益：Compose 动画与列表回收的帧尖峰减少；内存碎片下降。
- 验证：滚动帧时间 p99、分配次数计数。

### B12. 冷启动与重开稳定性包
- 原理：AOT 缓存证书轮换预热（导入/重签后后台预转换目标应用）；
  首帧占位保持上一帧/启动图去闪；全局状态统一注册表式会话重置
  （图层纹理、视频层、字体缓存、shadow 一并清），替代逐个单例补丁。
- 范围：husk-tl-aot.c、husk-tl-unity-app.c、husk-tl-dvm-android.c、
  AppRunner.java、宿主导入流程。
- 难度：中。工作量：M–L。依赖：B1（合成状态清单）。
- 收益：冷启动秒数下降、退出重开黑屏/串图根治、重签后首开不卡。
- 验证：杀 LC 后冷开计时；同一应用退出重开 10 次；切换应用 10 次无黑屏串图。

### B13. 解码格式补齐：AV1 + 软解回退提示
- 原理：kind_of 增加 video/av01 走 VT（15 Pro Max 硬解）；不支持的格式
  在 MediaCodecInfo 层如实上报，让应用自己降级而非黑屏。
- 范围：husk-tl-dvm-media.c、MediaCodec.java、MediaCodecInfo.java。
- 难度：低–中。工作量：S–M。依赖：B6/B7 后更稳。
- 收益：兼容与清晰度选项，功耗优于软解。
- 验证：芒果/动漫共和国 AV1 清晰度档可播或正确降级。

### B14. 热点命令 GPU 化子集（长期，先评估后立项）
- 原理：drawBitmap（图片纹理缓存+quad）、圆角矩形、文字图集三类热点
  转发 ANGLE，其余回退 CPU；等价 HWUI 子集，语义对齐是主要成本。
- 范围：Canvas.java、Gfx.java、graphics.c、husk-tl-dvm-android.c 新合成命令队列。
- 难度：高。工作量：XL（月级）。依赖：B1–B5、B10 全部完成且遥测证明
  CPU 光栅仍是主瓶颈。
- 收益：滚动 fps 上限再抬一档（目标 120Hz 设备 90+），功耗结构改善。
- 验证：以 B2 遥测的绘制耗时占比为立项门槛，不达标不启动。

### 依赖顺序速览

B2（尺子）→ B1（正确性）→ B4/B5（图层命中与去拷贝）→ B3（脏区）；
B6→B7（视频）；B8/B9 可并行插入；B10→B11（内存）；B12 依赖 B1；
B13 随时；B14 最后评估。

## 4. 建议的下一步 3 个里程碑（供拍板）

### 里程碑一：合成可信 + 可测（B2 + B1 + B9）
Build #23 真机先验核心大改，再修 Z 序/图层消失/超限回退，补遥测计数，
字体包改子集。验收：四目标应用弹层/选集无穿透无缺块；滚动与播放有
帧时间 p50/p95 与图层命中率数字；插件体积回落。工作量约 M 级一周内。

### 里程碑二：滚动与播放体感（B4 + B5 + B6 + B8）
图层部分裁剪进 GPU、内容更新去拷贝、视频 IOSurface 真零拷贝、
空闲静默与自适应节拍。验收：红果信息流滑动 fps 与命中率较里程碑一
明显提升；1080p 播放 10 分钟电量/发热下降且无上下闪；番茄静止阅读
唤醒次数与耗电下降。工作量约 L 级。

### 里程碑三：长稳与冷启动（B10 + B11 + B12，B7 视信息流需求插入）
内存预算与压力回收、位图池、会话重置统一化、AOT 预热；
若信息流多路预览成为刚需，把 B7 多视频层并入本里程碑。
验收：四应用轮换 + 30 分钟播放不 jetsam；退出重开/切换 10 次无黑屏；
重签后首开计时改善。工作量约 L 级。

三里程碑之后再用遥测数据决定 B3（脏区重绘）与 B14（命令 GPU 化）
是否立项，避免在没有数字时投入月级工程。
