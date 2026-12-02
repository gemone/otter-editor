# 渲染性能：基线、分层与复测方法

## 1. 分层（"随时可换核心"的边界）

```
Widget / App       只依赖 render::Backend（无 SDL 类型）
src/render/*       Backend 实现 + TextRenderer（TTF 文本）
src/sdl/*          唯一的 SDL 翻译单元；窗口/事件/渲染器/纹理
```

- 控件永远通过 `render::Backend::clear/draw_rect/draw_text/draw_text_styled/present/measure_text/measure_text_styled`
  绘制；换渲染核心（SDL 软件 / SDL GPU / 未来自研）只改 `src/sdl` 与
  `src/render` 的工厂，**不触碰任何 Widget**。
- 渲染后端选择在 `src/sdl/sdl.cpp` 的 `Window::create` 内是**策略**：
  `gpu → vulkan → opengl → software`；`SDL_VIDEODRIVER=dummy`（headless
  测试/基准）强制 software，避免在内存 surface 上探测 GPU。`OTTER_RENDERER=<name>`
  先试指定驱动再回退，供基准与用户诊断。启动日志打印实际后端名。
- 测试用的 recording Backend 与此同层，因此渲染策略变更不进入测试契约。

## 2. 测量工具

- `tests/bench_render.cpp`（`xmake build -y bench_render`，默认不构建）：
  dummy 驱动（`OTTER_BENCH_REAL=1` 走真实合成器），打开一个源文件，以
  ~60 notch/s 驱动 5s 滚轮，进程退出时打印：
  - `[render]` 帧数、draw 平均/总时长、geometry 次数/平均；
  - `[phase]` draw 分段：prep / paint（含编辑器正文）/ tabs / status / present；
  - `[text]` draw_text 调用/未命中、measure 调用/未命中、segment 数；
  - `[bench]` 进程 CPU 秒数。
- `OTTER_RENDER_STATS=1` 对真实实例同样生效（打印到 stderr），用于复测用户场景。
- perf 在本机沙箱内不可用（`perf record` 无法打开事件），因此以 phase 计时 +
  进程 CPU + 计数为主。

## 3. 基线（同名 bench、同一文件，5s）

**2026-11-30（帧限频 + 文本缓存按字符串/样式共享 + 2048² 图集）**：本机 Wayland 真实合成器、
GPU 后端、`bench_render` 两个模式：

| 模式 | 帧数 | draw/帧 | prep | paint | present | 进程 CPU |
|---|---|---|---|---|---|---|
| 滚动源码（60 notch/s） | 127 | 0.93 ms | 0.06 | 0.27 | 0.53 | **0.21 s / 5.3 s ≈ 4%** |
| 编辑源码（25 键/s，insert 态） | 127 | 0.86–1.3 ms | 0.41–0.56 | 0.10–0.17 | 0.28–0.53 | **0.23–0.34 s / 5.6 s ≈ 4–6%** |
| 编辑纯文本（无语法/LSP） | 127 | 0.48 ms | 0.02 | 0.10 | 0.29 | **0.13 s ≈ 2.3%** |

- 帧限频：dirty 帧不得超过 `OTTER_FRAME_HZ`（默认 120）预算；被推迟的帧会把下一次
  wait 收紧到剩余时间。120 帧预算 8.3 ms，实测 draw 0.5–1.3 ms，余量充足。
- 文本缓存按 **(字符串, 样式位)** 键控（普通/粗/斜/粗斜四个字体面），颜色每帧
  `TTF_SetTextColor`（不触发重新 layout），
  同一 token 的不同语法色共享一份 shape；图集按 2048² 创建，避免 CJK/emoji 回退把
  glyph 挤进第二个图集导致每次文本绘制拆成多次 draw call。
- 编辑源码时 `prep`（语法 span + 属性树构建）是剩余大头，纯文本 0.02 ms 对比源码
  0.4–0.6 ms；S3（带 padding 的 span 窗口/行级缓存）是下一步。

**历史对比（Linux Wayland 真实合成器，1280×800，滚轮模式）**：

| 实现 | paint/帧 | present/帧 | CPU 5s |
|---|---|---|---|
| 原始（software + 每次重 shape） | ~1.6 ms | 3.5–7.9 ms | 1.5–2.8 s |
| + 文本 shape/measure 缓存 | 0.6–1.8 ms | 同左 | 1.0–2.7 s |
| + 渲染器默认 GPU | 0.57–0.62 ms | 0.34–0.40 ms | **0.54–0.59 s** |
| + 帧限频 120Hz + 字符键控缓存 + 2048 图集 | 0.27 ms | 0.53 ms | **0.21 s** |

macOS（arm64，真实窗口）：

| 后端 | paint/帧 | present/帧 | CPU 5s |
|---|---|---|---|
| gpu（Metal） | 0.30–0.32 ms | 0.15 ms | **0.30–0.31 s** |
| software | 0.41 ms | 1.01 ms | 0.55 s |

Windows（QEMU VM，无可用 GPU 驱动 → 策略链回退 software）：

| 后端 | paint/帧 | present/帧 | 进程 CPU |
|---|---|---|---|
| software（回退） | 0.85 ms | 1.96 ms | 5.4 s（VM CPU 约为宿主 1/2 速度） |

结论：
1. **滚动 CPU 的大头是 `present`**：SDL3 软件渲染器每帧整窗
   `SDL_UpdateWindowSurface`；滚动时整块编辑器都在变，脏区无法省掉这次像素搬运。
2. 文本 shape/measure 缓存把每帧 ~70k 次 `TTF_SetTextString` 降到 ~2k 次
   （命中率 97%），paint 段降低约 40–60%。
3. 默认 GPU 后端后 present 降到 0.15–0.4 ms/帧，滚动 CPU 约为软件路径的
   1/4–1/5。
4. Windows VM 没有可用的 gpu/vulkan/opengl 驱动，策略链如实回退 software；
   真实 Windows 桌面应命中 GPU 后端（启动日志 `renderer: <name>` 可确认）。

### 已知卡顿上限

- **68 MB 文件跨窗解析**：流式文档每离开当前窗口一次会在 `prep` 段重解析。窗口边距按"最坏卡顿"
  定为 16 KiB 后，单次换窗的最大帧为 7.4–7.9 ms（仍在 8.3 ms 预算内，`318bf8b`）；再大的文件
  或更慢的边距设置会让它越过预算。彻底消除需要把窗口解析放到后台线程（tree-sitter 树可脱离
  源文本查询，但需快照拷贝与代际校验），风险高于收益，**暂不做**，已列为后续候选。
- `OTTER_RENDER_STATS=1` 会对任何超预算帧打印 `[slow] total=… prep=… paint=… present=… first_line=… rows=…`，
  卡顿报告可直接定位阶段。

## 3.5 增量合成（第一版）

**分层**：SDL 的离屏能力（`sdl::Texture` / `Renderer::create_target/set_target/draw_texture/set_clip`）
只暴露为 `render::Backend` 的 target 原语；控件仍只认识 `Backend` 的绘制方法，测试 fake 用默认
实现（返回 null = 直接画窗口），不需要改动。

**策略**：终端可见时 App 在离屏 target 上合成整帧；当一帧的**唯一**脏源是终端输出（事件排水里
没有别的脏、无弹层、终端可见），只清终端矩形并只画终端面板，其余像素保留上一帧，最后把 target
拷贝回窗口。其它情况整帧重画（保证正确性：状态栏/标签栏/弹层都不做细粒度脏区推断）。

**实测**（终端持续输出 5 s，GPU 后端，`bench_render term`）：

| 路径 | draw/帧 | terminal-only 帧 | CPU |
|---|---|---|---|
| 直接画窗口（`OTTER_NO_FRAME_TARGET=1`） | 1.06–1.08 ms | 0 | 0.33 s |
| 增量合成 | 0.88–0.99 ms | 32–37 / 36–41 | 0.33–0.35 s |

draw 降低约 15%；CPU 持平是因为终端自身的逐格渲染才是该场景的大头。价值在于架构就位。

**编辑器区域帧：实测否决（2026-12-01）**。把"仅编辑器输入"（事件排水里只有 key/text/wheel、
焦点在编辑器、无弹层、无 pending 序列、无 `filetree.render` 槽位）也纳入区域判定，
只清编辑器槽 + 状态栏并跳过文件树/输出/终端，已实现并 A/B 实测：

| 路径（侧边栏滚动 5 s） | draw/帧 | paint | text 调用/帧 | CPU |
|---|---|---|---|---|
| GPU 直接画窗口 | 0.69 ms | 0.32 ms | 132 | 0.17 s |
| GPU 编辑器区域帧 | 0.68 ms | 0.30 ms | 111 | 0.17 s |
| software 直接画窗口 | 2.71 ms | 0.88 ms | 231 | 0.39 s |
| software 编辑器区域帧 | 5.28 ms | 1.22 ms | 209 | 0.74 s |

GPU 后端下文件树一帧只值 ~0.02 ms（A/B 实测 paint 0.32→0.30 ms；省下 21 次 text draw，
按 ~2 µs/次上界 ≈0.04 ms，测量值更小），省不出可测的 CPU；
software 后端反而因为 target 往返（整窗 blit 在 CPU 上多 ~2 ms/帧）翻倍变慢。结论：区域判定只对
**终端输出**这种大面积高频脏源有意义，编辑器区域不值得它的状态推断风险 —— 代码已回退，结论留档。

**已知约束**：target 是窗口尺寸（绘制坐标系）；终端关闭即释放；`OTTER_NO_FRAME_TARGET=1`
强制直接路径用于 A/B 或排障。software 后端下 target 往返约 +1.5–2 ms/帧（整窗 blit 在 CPU 上），
区域帧的收益必须大于这部分成本才成立（终端输出满足，普通编辑不满足）。

## 4. 复测

```sh
xmake build -y bench_render
./build/linux/x86_64/release/bench_render "$PWD/src/app/app.cpp"          # headless
OTTER_BENCH_REAL=1 ./build/linux/x86_64/release/bench_render "$PWD/src/app/app.cpp"   # 真实合成器
OTTER_BENCH_REAL=1 OTTER_RENDERER=software ./build/.../bench_render ...   # 对照软件路径
OTTER_RENDER_STATS=1 ./build/linux/x86_64/release/otter                    # 实际使用
```

## 5. 优化点清单（按实测收益排序）

**侧边栏基线（`OTTER_BENCH_FILES=1`，仓库文件树，5s，GPU 后端，2026-12-01 复测）**：
滚动 draw 0.80 ms（paint 0.32 ms，含文件树）；编辑 draw 0.56 ms（paint 0.21 ms）；
CPU 滚动 0.19 s（~3.8%）、编辑 0.15 s（~3.0%）、8 标签 0.17 s。
**空闲**（`OTTER_BENCH_SECONDS=20 bench_render idle`，终端可见）：20 s 只画 6 帧、
CPU 0.11 s ≈ **0.55%**（含启动开销），满足计划的"空闲 ≤1%"。
首帧 max 5–6 ms 是一次性开销（文件树首次列目录/窗口初始化）。

**大文件基线（2026-12-02 复测：68 MB / 220 万行 C++，`bench_render`，GPU，侧边栏）**：
滚动 draw 平均 0.57 ms、最大帧 7.77 ms（含一次 2.4 ms 的换窗解析；`[syntax]` 行里
`window_ms` 是整场换窗总耗时）、CPU 0.16 s（3.2%）、RSS 58 MB；编辑 0.48 ms、CPU 0.13 s（2.6%），
一次打字突发只重解析 1 次。帧时分布（`[frame]` 行，0.1 ms 直方图）：滚动 p50 1.20 / **p95 1.80** /
p99 2.20 ms，编辑 p50 0.80 / **p95 1.00** / p99 2.50 ms——均远低于计划的 P95 < 16 ms 与 8.3 ms 帧预算。
（同一命令两次运行的均值有 ±30% 抖动，来自合成器/宿主负载；P95 用来判预算。）

已完成：

| 项 | 收益（Linux/GPU，实测） |
|---|---|
| 文本按 (字符串, 样式位) 缓存 shape，颜色 per-draw | reshape 70k→2k 次/5s；paint ~1.6→0.6 ms |
| 默认 GPU 后端（策略链 + dummy 强制 software） | present 3.5→0.35 ms；滚动 CPU ~29%→~11% |
| 帧限频 120Hz（`OTTER_FRAME_HZ`，延迟帧持久化到绘出） | 事件速率不再等于重绘速率；编辑 CPU ~7%→~5% |
| 图集 2048² | 避免 CJK/emoji 回退触发多图集拆分 |
| span 缓存 margin 4096→1024 + 批量填充 | 编辑时 syn_query ~0.48→~0.09 ms/帧 |
| 捕获色透明查找 | 每 span 一次免分配查找 |
| 显示刷新率自适应（窗口/显示器事件重查） | 60Hz 屏不再按 120Hz 驱动 |
| 属性树 append/reserve（去掉 O(n²) 去重扫描） | 大文件滚动 prep 2.9→0.85 ms |
| 大文件重解析延迟到打字停顿（stale 期暂停着色） | 3.5 MB 文件 126 键：解析 126 次→1 次，编辑 CPU 5.4s→0.47s |
| 流式窗口边距按"最坏卡顿"定尺寸（1 MiB→128 KiB→**16 KiB**） | 68 MB 文件单次换窗最大帧 240–380ms→**7.4–7.9ms**（进入 120fps 预算；总解析量不变，代价是窗口起始处解析上下文变浅） |
| 终端改为 IO 线程推一次 SDL 唤醒事件（替代 16ms 轮询） | 终端可见空闲时几何调用 321→27 次/5.3s |
| 标签栏不做缓存（实测 16 标签仅 +0.04 ms/帧） | 明确跳过，避免无谓失效面 |
| 同色相邻分段合并成一次 text 绘制 | 代码行 text 调用 ~8% 减少（211→195/帧）；带隐形缺口的分段不合并 |
| 矩形/文本分层批处理 | **实测否决**：每帧仅 10 次矩形调用，可省的批中断上限极小 |

待做（按预期收益排序）：

1. ~~**行级保留缓存**（S3）~~：**实测否决（2026-12-02）**。缓存每视觉行的展开文本与 segments 只能省下
   `paint` 中约一半的逐行构建；当前 paint 全量只有 0.17–0.32 ms（大文件 68 MB 为 0.20 ms），
   最多再省 ~0.1 ms/帧（120 Hz ≈ 1% CPU），却要引入 (doc revision, syntax generation, wrap, theme,
   行号宽…) 的失效面。收益/风险不划算，不做。
2. **矩形/文本分层绘制**（研究结论 1）：GPU 后端只合并相邻同材质几何命令；把所有实心矩形批量在前、文本在后可把每帧 draw call 从数百降到个位数。需要 Backend 增加"延迟矩形批次"，注意光标/选区覆盖层的顺序语义。
3. **脏区合成（S4）**：GPU 下 present 已 ~0.35 ms，收益主要在减少绘制调用；`SDL_SetRenderTarget` 会 flush 且 present 前禁止，必须自带 frame texture。
4. **语法增量重查询**：编辑后只查询 changed ranges ∩ 可视窗口（现在整窗重查）。
5. **面板懒加载缓存**：tag bar 每帧重建 items（含 per-tab measure_text、可选 Lua ask）；多标签/多面板项目下可缓存为 (tabs, widths, theme) 键控。
6. **流式文档滚动**：行索引前向扫描在持续输入时可能落后（后台扫描只在 idle 跑），可提高扫描优先级。
7. **vsync 模式**：可选 `SDL_SetRenderVSync(1)` 让 present 自行阻塞（低延迟模式仍用显式 pacing）。

## 6. 未做的部分（后续阶段）

- ~~行级保留缓存~~（S3 前半）：2026-12-02 实测否决，见 §5 第 1 项。
- ~~逐像素对比~~（S0 验收的"视觉一致"）：本仓库没有截图/像素基线工具链；等价证据是既有
  render/syntax 套件（绘制调用序列、span 断言、stale 契约）加人工实测。16 KiB 窗口的
  精度取舍已写进 `syntax.cpp` 注释（窗口前 >16 KiB 开始的多屏构造可能降级）。若以后要查
  视觉回归，需要先引入帧哈希（读回 backbuffer）工具，属新项。
- **带 padding 的语法/属性窗口**（S3 后半）：未做，也不再需要。span 缓存已有
  viewport ±1 KiB 的记忆化窗口，`syn_query` 0.03 ms/帧；流式文档的换窗策略走向了
  反方向（16 KiB 窗口换"无卡顿"），prep 全程 ≤0.10 ms/帧。
- 脏区合成：在 GPU 后端下收益主要来自减少绘制调用，而非 present；
  是否值得做以 phase 数据为准（当前 paint 已 < 0.7 ms）。
- **clip 是兜底**：`Backend::set_clip/clear_clip` 自阶段 17 起被编辑器正文、终端、
  引用带/peek 与浮层卡片使用；单行面板仍先用 `text_fit`/`fit_status_text` 截断，
  clip 只拦“仍量宽”的 fallback 字形或竞态，不替代省略号。
- `present()` 之后 backbuffer 内容未定义，任何增量合成都必须自带 frame
  texture，不能依赖 backbuffer 保留。
