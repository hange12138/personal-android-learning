# 性能研究：Andarium 路线与 Husk Java UI 硬件加速

日期：2026-12-29。结论先行。

## 结论

1. **Andarium 流畅不是因为模拟更强，而是因为它跑的是真安卓**：真 LineageOS + 真 HWUI/Skia 硬件加速绘制，图形命令最终走 Vulkan→Metal。我们跑的是翻译层自写的 Java 框架，UI 是 CPU 软件绘制，先天差一档。
2. **游戏流畅、Java UI 卡，是同一引擎的两条完全不同的渲染路径**，不矛盾：游戏/Unity/GLSurfaceView 的 GL 命令经 ANGLE 直通 Metal GPU；Java View/Compose 的绘制命令被翻译层用 CoreGraphics 在 CPU 位图上逐条执行，再整帧拷贝+上传纹理。
3. **给 Java UI 做真硬件加速可行但工程量大**（等价于重写一个 HWUI 子集）；短期性价比最高的是降分辨率、脏区上传、去掉整帧 memcpy、帧节拍跟随屏幕刷新率这几项引擎小改。

## 1. Andarium 是什么

- 开源项目 [imxieyi/Kernarium](https://github.com/imxieyi/Kernarium)，GPL-2.0-or-later；Andarium 是其上的安卓应用，官网 kernarium.com/andarium。曾上架 App Store 后被苹果以 2.5.2/1.1 下架，现只能自签侧载。
- **不是 QEMU**。路线是 User-mode Linux（UML）：把主线 Linux 6.18 内核编译成原生 arm64 代码，链接进 iOS 运行时框架，内核原生运行、无 CPU 模拟；只有用户态程序用 iSH 式线程解释器模拟（SMP 多核），另有系统库 AOT 翻译（默认开）和可选 StikDebug JIT（官方称重负载更快，社区称 CPU 提升可达一倍以上）。
- 客人系统是完整 LineageOS 24（Android 17），含 framework、系统服务、启动器，可 root（Magisk）。所以 HWUI、SurfaceFlinger、Skia Ganesh/Graphite 都是真安卓原装实现，硬件加速天然成立。
- **图形栈**：Vulkan 1.4 经 Mesa 的 KosmicKrisp（Vulkan→Metal 驱动）直达苹果 GPU；OpenGL 4.6/GLES 3.2 经 Zink（GL→Vulkan）再到 KosmicKrisp；视频编解码走 VideoToolbox。显示支持 ProMotion 120Hz。
- 要求 iOS 26+、A14/M1 以上；JIT 可选；体积约 1 GB 量级（完整系统镜像），远大于我们的引擎插件（57 MB）。
- 帧率：官方未给统一数字；120Hz 显示、GPU 直通使 UI 滚动跟手是其卖点，社区反馈重游戏仍可能慢（用户态解释执行是瓶颈）。

### 能借鉴什么

- **借鉴不了它的 UI 流畅本身**：那来自真 HWUI，我们没有真安卓 framework，抄不来；除非整体换路线跑完整系统（用户已明确不要）。
- 可借鉴的点：
  - **帧同步跟随显示刷新率**：它把 120Hz 暴露给客人系统；我们引擎把 Choreographer/VSYNC 写死 60Hz，ProMotion 设备白白损失一半节拍（见下）。
  - **图形命令直通 GPU 而非像素搬运**的原则：它的每一层（Zink/KosmicKrisp）都转发命令、不回读像素；我们 Java UI 路径恰恰是像素搬运，这是优化方向的参照系。
  - **AOT + 可选 JIT 分层**与我们免 JIT 转换思路一致，无新东西。
  - KosmicKrisp/Zink 若将来要支持 Vulkan 游戏可评估，但与当前影视/UI 目标无关。

## 2. Husk 两条渲染路径（本地源码核实）

### 游戏/原生 GL：直通 GPU

- 应用的 EGL/GLES 上下文是真 ANGLE 上下文（`husk-tl-dvm-android.c` 注释：app contexts are real ANGLE contexts），ANGLE 把 GLES 翻译成 Metal。Unity、cocos、GLSurfaceView、SurfaceView 的绘制命令直接上 GPU，CPU 只发命令，所以流畅。
- SurfaceView 用 pbuffer，`eglSwapBuffers` 拷进纹理由渲染线程合成到窗口下层——仍是 GPU 内拷贝。

### Java View/Compose：CPU 软件绘制 + 整帧搬运

- `Canvas.isHardwareAccelerated()` 返回 false，`View.isHardwareAccelerated()` 返回 false（java-framework）。
- `RecordingCanvas.isHardwareAccelerated()` 返回 true 是假象：它只是让 Compose 愿意用 RenderNode 图层；`RenderNode.beginRecording` 实际是分配一张 Bitmap，内容画进位图，`drawRenderNode` 再把位图贴回主画布。没有 display list、没有 GPU 合成，图层越多位图贴图越多。
- Canvas 本体是 CoreGraphics 的 `CGBitmapContext`（`husk-tl-dvm-graphics.c`，约 1500 行）：每条 drawRect/drawText/drawBitmap 都在 CPU 上光栅化进预乘 RGBA 位图。没有 Skia（源码里只有一处注释提到 SkRRect 语义）。
- 呈现：`G_present` 把整帧位图 `memcpy` 一份（2x 分辨率约 6.4 MB/帧），GL 线程 `ov_upload` 用 `glTexSubImage2D` 整帧上传纹理，再画一个全屏 quad。一次滚动帧 = CPU 光栅化 + 全帧 memcpy + 全帧上传。
- 节拍写死 60Hz：Java `Choreographer.FRAME_NS = 16_666_667`，原生 AChoreographer `VSYNC_NS` 同值，刷新率回调报 60Hz；`eglSwapInterval(1)`。120Hz 屏幕也只跑 60 节拍，帧时间超 16.7ms 直接掉到 30 档。

## 3. 硬件加速可行性

### a) 现状

无 HardwareRenderer 实现（java-framework 无此类的真实实现），RenderNode 是位图图层，Canvas 是 CoreGraphics 软件光栅。`isHardwareAccelerated` 的 true/false 只是给应用看的标志，改标志不改变绘制方式，Compose 反而可能因此走更多图层路径、更慢。

### b) 把 Canvas 命令转发到 GPU 的工作量

- 等价于实现 HWUI 的子集：display list 录制、图层合成、文字图集、路径镶嵌、阴影/模糊/渐变 shader、图片纹理缓存。安卓官方这套是 Skia Ganesh/Graphite + HWUI 数十万行。
- 现实的子集路线：只加速最热的几类操作（drawBitmap、drawRect/圆角、drawText、图层平移合成），其余回退软件绘制再上传。难点在语义对齐（裁剪、混合模式、颜色过滤、RenderEffect）和缓存失效，估算数周到数月，且要持续跟应用的绘制用法打补丁。
- 引入 Skia 本体（Ganesh/Metal 后端）理论上最正统：Canvas API 本就是 Skia 的 Java 映射。但 Skia 体积大（数十 MB）、构建链重（GN/Ninja + iOS 工具链）、与现有 CoreGraphics 语义（字体、色彩）要逐项对齐，同样是月级工程，且引擎体积翻倍。
- Wine/Darling 的借鉴有限：Wine 靠把 D3D/GDI 命令转发到宿主图形 API，且 GDI 至今仍有大量软件路径；Darling 的图形栈成熟度远低于其文件系统层。共同教训是：命令转发式加速是长期工程，没有捷径；先做像素路径的减负更划算。

### c) 引擎侧可做的优化（按性价比排序）

1. **降渲染分辨率**（宿主已做，默认 1.5x，可切 2x/1x）：像素数线性决定光栅化+拷贝+上传成本，零引擎改动，立竿见影。
2. **去掉整帧 memcpy**：`G_present` 改双缓冲交换指针（位图池轮换），省每帧约 6.4 MB 拷贝。改动小（graphics.c 一处 + Java 侧位图生命周期配合）。
3. **脏区上传**：记录每帧实际重绘区域（View 失效区域已有信息），`ov_upload` 只 `glTexSubImage2D` 脏矩形。滚动时脏区常是全屏，收益有限；静止/局部动画时收益大。中等改动。
4. **帧节拍跟随屏幕刷新率（120Hz）**：Choreographer 与 AChoreographer 的周期改为宿主传入的实际刷新率。注意：软件绘制帧时间不变时，120Hz 节拍只会让掉帧更碎（能跑 45 帧就不锁 30 档），对滚动跟手感仍有正收益；但动画时长/插值按帧数走的应用可能变速，需实测。改动小。
5. **图层位图缓存复用**：RenderNode 位图在内容未变、仅变换变化时（滚动中的列表项）避免重录制。Compose 已有部分缓存，翻译层侧可加内容哈希跳过。收益看应用，中等改动。
6. **文字绘制缓存**：drawText 是 CoreText 逐条排版+光栅，列表滚动中重复文本多；做字形/整行位图缓存可省 CPU。中等改动。
7. **真硬件加速子集**（见 b）：长期项，月级，不建议现在启动。

## 建议顺序

先真机验证 1.5x/1x 的 fps（运行页已显示真实帧率）；若 1.5x 能稳 50+，短期够用。随后做 2+4（去 memcpy + 120Hz 节拍，都是小改），再评估 3/6。硬件加速子集等影视应用兼容性主线稳定后再议。
