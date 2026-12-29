# 核心合并版变更说明（2026-12-30）

> 依据 `docs/ALINK-ANDARIUM-DEEP.md` 及三份分报告。Build #23 引擎 83.6 MB，
> 真机反馈：滑动不流畅、视频上下闪。本版按学习成果合并落地，不改本体、
> 不动 32 位接口。

## 本版合并清单

1. **帧计量**：帧间隔五桶（<8/8–16/16–33/33–50/>50 ms）+ slow 帧分项计时
   （UI 上传、视频上传、图层合成、swap）+ 图层 hit/upload/miss/stale/drop，
   约 5 秒一行 `perf:` 日志；解码侧每 300 帧一行 metering；Java 侧
   `TL_DIRTY_STATS` / `TL_LAYER_STATS`。
2. **合成正确性**：resident 注册表为纹理驻留唯一事实源（淘汰不清本帧、
   无像素画旧纹理不清洞）；图层上限动态扩容至 256、超限计数不静默丢；
   新增 `layerQueueEx`（scissor 裁剪、圆角 SDF、z 序排序、负 dw/dh 镜像）；
   Java 侧上层窗口（弹层/Dialog）/dim 与图层相交时抑制 GPU 图层，防穿透。
3. **上下闪根治**：根因是视频矩形快照与 UI 透明洞时机错位（视频先到洞后到、
   滚动中洞移矩形未跟、隐藏时洞未填先撤视频），加 pacing 追赶放大。
   修复：原子呈现 hold（几何变化无 UI 帧配对时保持上一完整帧 ≤2 tick，
   超时呈现不回读）；视频洞闩锁 `videoHoleRect` 与 UI 帧同一 composite
   生效、洞矩形随 layout/滚动同帧跟随；延迟隐藏；错过 tick 直接丢弃重锚。
4. **编码档位拦截**：枚举表本无 ByteVC2/软解/AV1 条目可剥，拦截做在请求
   入口——ByteVC、H266/VVC、AV1、已知软件解码器名在
   list/find/create/configure/isFormatSupported 全入口拒绝并日志去重，
   逼应用改选 AVC/HEVC 硬解。AV1 无解码路径故不广告（芯片探测结果打日志）。
   未做 ByteVC2→HEVC 重定向（兼容性未真机验证，拒绝改档更安全）。
5. **脏区重绘**：invalidate 脏矩形上报合并，三缓冲并集裁剪重绘；
   覆盖 >45%、结构变化、窗口/洞变化、WebView 等回退全量；脏帧中止同帧
   全量重做，present 前兜底。`presentDirty` 只上传变化带、跳过整帧 memcmp。
   边界：仍全树遍历（省光栅化不省遍历），Compose 整窗失效仍全量。
6. **视频上传**：CVOpenGLESTextureCache 需 EAGLContext，与 ANGLE EGL
   上下文不兼容，未上；改单次 texSubImage + GL_UNPACK_ROW_LENGTH
   （扩展探测 + glGetError 验证，失败永久回退逐行）。解码 session 复用：
   flush 不重建、stop 后可 reconfigure 跨集复用、参数集兼容复用、
   session 失效重建并重提当前 AU。
7. **空闲/thermal**：空闲 >60 tick 降唤醒节拍（上限约 16.7 ms 保触控延迟）；
   帧时间 governor：slow 合成帧占比 >30% 时 pace 120→60→30 逐级降、
   连续干净窗口升回。未用 ObjC thermalState（避免未验证动态调用）。
8. **字体子集**：`scripts/build-engine.sh` 优先复制仓库 `engine/fonts/`
   子集（Regular 1.9 MB + Bold 2.0 MB + LICENSE），缺失才回退下载完整
   OTF 并告警。预计插件由 83.6 MB 回落到约 57–61 MB。

涉及文件：`husk-tl-dvm-android.c`、`husk-tl-dvm-graphics.c`、
`husk-tl-dvm-media.c`、`ViewRoot.java`、`Gfx.java`、`RenderNode.java`、
`SurfaceView.java`、`View.java`、`Canvas.java`、`MediaCodec.java`、
`MediaCodecList.java`、`MediaCodecInfo.java`、`scripts/build-engine.sh`。

## 真机验证清单

设备：iPhone 15 Pro Max / iOS 27.3.1 / 免费 Apple ID 自签。

- [ ] 插件导入更新、重启 LC，目标应用（红果/番茄/芒果/动漫共和国）启动正常
- [ ] 视频播放无上下闪；滚动中播放、seek、切集、横竖屏、暂停/续播
- [ ] 列表滑动流畅度与 fps 显示；日志 `perf:` 行的桶分布与 slow 分项
- [ ] 弹层/对话框不被图层穿透；圆角卡片、列表边缘裁剪无异常
- [ ] 编码拦截日志：应用改选硬解档位，无黑屏无声；播放发热观感
- [ ] 字体中文 Regular/Bold 正常，无豆腐块
- [ ] 长时间播放发热与 pace 档位日志；后台切回、退出重开
- [ ] 插件体积约 57–61 MB；日志无字体子集缺失告警、
      `video: GL_UNPACK_ROW_LENGTH` 探测行与画面正常（无斜切）

## 已知遗留

- Z 序真修复需 UI 位图按窗口分段与图层交错；本版 Java 上层抑制 + z 排序兜底。
- 多视频层、AV1 解码路径、跨实例 session 池、真零拷贝（ANGLE/IOSurface
  绑定验证后立项）。
- 应用完全绕开 MediaCodec 自带软解时拦截无从下手（无档位配置注入点）。
