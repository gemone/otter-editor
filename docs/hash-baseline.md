# 内容哈希基线（BLAKE3 改造前）

记录时间：2026-11-05。本文件是切换到 BLAKE3 + 4 MiB 块锚点之前的**现状基线**，
后续对比性能与行为以这里为准。

## 当前标准

| 项目 | 现状 |
|---|---|
| 内容算法 | SHA-256，整文件，hex |
| 打开时计算 | 仅当 `<undo_dir>/manifest.json` 存在：流式文档经 `Document::for_each_span`，堆文档对整串 |
| 保存时计算 | `App::stream_document` 在写盘循环里增量计算（哈希与写盘重叠） |
| 持久化 | `manifest.json` version 2 的 `base_doc_hash` |
| 判定 | 字符串全等；不等即清空 journal 重建 |
| 路径键 | `sha256_hex(canonical path)`（`src/history/paths.cpp`） |
| 块哈希 / 文件元数据 | 无 |
| 流式阈值 | `App::stream_threshold_` = 64 MiB |
| Mapped Rope | 单次整文件 mmap；逻辑叶 128 MiB |
| 测试 oracle | `history_*` 以 `sha256_hex` 作为不透明的内容摘要 |

关键代码：`src/history/sha256.{h,cpp}`、`src/history/manifest.{h,cpp}`、
`src/history/undo_journal.cpp`、`src/app/app.cpp`、`src/editor/editor.cpp`。

## 实测基线（Linux 16 核，clang 22 -O2）

| 场景 | 数值 |
|---|---|
| SHA-256 微基准（256 MiB 缓冲） | **288 MiB/s**（两次 288.8 / 285.9） |
| 1 GiB 应用层保存（GUI，含哈希 + 写盘） | 4.0 s 墙钟 / 3.6 s CPU |
| 1 GiB 纯写盘（bench_stream，不含哈希） | 1.6 s |
| 10 GiB 纯写盘（bench_stream，不含哈希） | 10.5 s |
| 推算 10 GiB 应用层保存的哈希成本 | ≈37 s |

微基准方法：`Sha256::update` 处理 256 MiB 确定性缓冲，取 `steady_clock` 墙钟。

## 本次裁决（2026-11-05）

1. 内容哈希改用 **BLAKE3**（xmake-repo `blake3 1.8.7`，CC0）。
2. **4 MiB 固定块**哈希；不做逐级分片，保留单次整文件 mmap（1 个 VMA）。
3. 流式/mmap 阈值从 64 MiB 降到 **1 MiB**：堆路径 read+复制 1–4 MiB 要 17–27 ms，
   mmap 只要微秒级；1 MiB 阈值让 1/2/4 MiB 文件的打开体验落在同一条线上。
4. 旧 journal（manifest v2 / SHA-256 锚点）**直接丢弃重建**，不做迁移。
5. 路径键继续用 SHA-256（换算法会 orphan 已有 undo 目录）。

## 验收基线

- BLAKE3 单线程 ≥ 1 GB/s（预期 3 GB/s+）。
- 1 GiB 有 journal 打开（元数据命中）≤ 0.5 s；10 GiB ≤ 5 s。
- 10 GiB 保存总耗时相比无哈希基线增加 < 20%。
- 三平台 `xmake test` 16/16。

## 改后实测（2026-11-05，Linux 同机）

`bench_stream` 在同一份映射上依次跑 SHA-256、BLAKE3、4 MiB 块哈希：

| 文件 | SHA-256 | BLAKE3 | 块哈希（4 MiB） | 纯写盘保存 |
|---|---|---|---|---|
| 1 GiB | 3804 ms（269 MiB/s） | **243 ms（4214 MiB/s）** | 245 ms / 257 块 | 1.85 s |
| 10 GiB | 39192 ms（261 MiB/s） | **3165 ms（3236 MiB/s）** | 2621 ms / 2560 块（3908 MiB/s） | 16.1 s |

- BLAKE3 比原 SHA-256 快 **12–16 倍**；块哈希与单次 BLAKE3 基本同速（4 MiB 切分开销可忽略）。
- 保存路径只算块哈希：10 GiB 的哈希开销约占纯写盘时间的 **16%**，满足 < 20% 门禁。
- 打开带 journal 的文件若文件元数据未变，**不读任何内容字节**（`history_test` 的 anchor 用例断言块回调 0 次）。
- 三平台都直接使用 xmake-repo 的官方 `blake3 1.8.7`：Linux/macOS 为 clang + SIMD 汇编，
  Windows 为 MSVC + MASM（根 `xmake.lua`：Windows `set_toolchains("msvc")`，其余 clang），
  没有自定义包定义。Windows MSVC 全量构建 + 16/16 套件已通过。

## 全尺寸体验 profile（2026-11-05）

`bench_edit` 覆盖完整编辑动作：backspace / delete / enter / 替换选区 / 粘贴 /
双光标（每项立即 undo），再做头/中/尾插入、整行删除、4 次 undo/redo、保存、
重开并用 BLAKE3 校验。每个尺寸都输出 `verify=1 sweep_exact=1 undo_exact=1`。

| 尺寸 | open_ms | hash_ms | scan_ms | 编辑最大值 | save_ms |
|---|---|---|---|---|---|
| 64 KiB | 0.35 | 0.06 | 0 | 0.003 | 17.3（fsync 下限） |
| 256 KiB | 1.9 | 0.36 | 0 | 0.005 | 18.7 |
| 512 KiB | 3.7 | 0.47 | 0 | 0.004 | 19.1 |
| 1 MiB | 0.012 | 0.40 | 0.14 | 0.020 | 18.9 |
| 2 MiB | 0.012 | 0.72 | 0.18 | 0.020 | 20.0 |
| 4 MiB | 0.011 | 1.21 | 0.38 | 0.032 | 20.5 |
| 6 MiB | 0.009 | 1.47 | 0.55 | 0.021 | 21.0 |
| 8 MiB | 0.011 | 1.96 | 0.75 | 0.026 | 23.2 |
| 10 MiB | 0.015 | 2.54 | 0.94 | 0.023 | 24.1 |
| 100 MiB | 0.011 | 25.1 | 10.1 | 0.029 | 87.0 |
| 1 GiB | 0.03–0.05 | 425 | 118 | 0.18 | 749 |
| 2 GiB | 0.058 | 532 | 206 | 0.17 | 1647 |
| 10 GiB（1 MiB 长行） | 0.31 | 2958 | 830 | 2.4（冷页 I/O） | 5985 |

macOS（Apple Silicon）同一矩阵全部 `verify=1`：≥1 MiB 的 open 为 0.015–2.0 ms，
1 GiB/2 GiB 的中/尾编辑 0.06–0.16 ms，保存 1.55 s / 2.54 s。

Windows Server 2025 VM（MSVC 14.44，VirtIO）同一矩阵（64K–2G，12 档）全部
`verify=1`：≥1 MiB 的 open 为 0.06–0.20 ms，1 GiB/2 GiB 的中/尾编辑
0.05–0.12 ms、undo/redo 0.06–0.20 ms，保存 3.08 s / 8.31 s（VirtIO fsync 较慢）。
小阶段的 CPU 读数按 Windows 15.6 ms 时钟粒度量化，故常显示 0 或 15.6。

读取口径：≤10 MiB 的保存是 fsync 下限主导（多次运行 17–45 ms 波动，不随尺寸增长）；
mmap 打开本身是 O(1)，冷缓存 + 内核回收时首跑可能出现毫秒级抖动（10 GiB 首次 91 ms、
复跑 0.31 ms），不是算法成本。

两项实现修正让“所有尺寸一条水平线”成立：

1. **1 MiB 阈值**：原来 2 MiB 走堆路径（read+复制）要 17 ms，4 MiB 走 mmap 只要
   0.01 ms——1/2/4 MiB 之间有明显断崖。阈值降到 1 MiB 后三者 open 都 ≈0.01 ms；
   1 MiB 以下按大小线性（≤3.7 ms），全部低于一帧。
2. **行索引随编辑平移**：原来任何编辑都会丢弃编辑点之后的全部行检查点，下一次
   远距离点击/跳转要从编辑点重新扫描到目标（1 GiB 中/尾编辑 57 ms，2 GiB 115 ms，
   undo/redo 113/216 ms）。现在 `LineIndex::note_insert/note_erase` 按编辑的
   字节/行增量平移检查点（删除范围内的检查点丢弃；只有“部分扫描前沿落在删除
   区间内”时回退到重扫），索引保持 complete。1 GiB/2 GiB 的中/尾编辑、undo/redo
   降到 **0.04–0.18 ms**，与文件大小无关。检查点同时设 1 MiB 字节上限，长行文件
   （如 10 GiB、1 MiB/行）的最坏行查找也不会退化成 GB 级扫描。

仍随规模线性的是固有成本：首次全文件行扫描（GUI 中在后台线程，`bench_edit`
同步调用 `line_count()` 以计入 profile）、保存时的块哈希（3–4 GB/s）和磁盘 I/O。
带 journal 的打开走元数据命中，不读内容字节，与表里的 `hash_ms` 无关。

复现：

```bash
xmake build -y bench_edit
xmake run bench_edit generate /tmp/1g.txt 1073741824
xmake run bench_edit run /tmp/1g.txt
```

CSV 列含每阶段墙钟、进程 CPU（user+sys）、RSS，以及 `bs/del/enter/replace/paste/
multicursor` 每个动作的耗时与校验位；GPU 只在 GUI 中出现，不在该基准内。

## 保存路径：不可变快照 + 后台写入（2026-11-05）

原保存完全在 UI 线程：窗口在 1 GiB 保存时冻结 0.75–0.91 s（Linux）/3.08 s（Windows），
2 GiB 时 1.65 s / 8.31 s。现在改为：

- `Document::snapshot()` 在 UI 线程取不可变切片：mapped 叶子零拷贝（共享
  `Mapped_file` + 文件偏移），堆叶子复制文本；后台线程只读快照，**不碰 rope**，
  因此不需要 rope 锁，保存期间编辑器可以继续输入。
- 工作线程复用 `file::write_atomic_stream`，边写边算 4 MiB 块哈希并上报进度；
  主线程在 `service_timers` 轮询完成，状态栏显示 `Saving... N%`。
- 保存点语义：快照时记录 `journal.head_seq()` 作为 token；完成时
  `mark_saved(anchor, token)` 把 base 设到快照点，保存期间的新编辑仍算未保存，
  undo 回到快照点即 clean。打开/再次保存/退出在保存期间门控（退出延迟到完成后
  重新走未保存守卫）；`quit_forget` 同样延迟到锚点落地后再丢弃。
- 正确性：快照后继续编辑、保存写出的仍是快照；测试覆盖 `document_test` 的快照
  稳定性、`history_integration` 的 token 崩溃重放、`app_test` 的“保存中编辑”。

GUI 实测（Linux sway + wtype + grim，2 GiB 文件）：保存中状态栏依次显示
`Saving... 8%`、`Saving... 3%`，同时按键把模式切到 INSERT（Col 1→5）并写入
`qtest`；保存完成后磁盘文件哈希与保存前**完全一致**（不含 `qtest`），标题保留
脏标记；再次保存后文件包含新输入、标题恢复干净。三平台 `xmake test` 16/16。

