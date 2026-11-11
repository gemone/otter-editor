# 阶段 13：UI 视图层、文件树与 Lua 集成

本文描述阶段 13 落地后的最终形态：Panel 容器 / Widget 内容的视图模型、可配置 wrap 与滚动条、
文件树与工作区功能、Lua 绑定、默认键位、主题样式以及已知限制。

## 1. 分层与所有权

```
Document ── Viewport（行文本缓存） ── Display_map（视觉行/锚点/横向偏移）
                                          └ Editor_view（像素、绘制、命中）
Panel（id + rect + visible + unique_ptr<Widget>）
  ├ Editor_view     kind = editor
  ├ File_tree_view  kind = filetree
  ├ Output_view     kind = output
  └ Placeholder_view kind = placeholder
App：文档、编辑器、Viewport、脚本引擎、LSP、状态栏、浮层（所有权不变）
Focus_manager：持有 Panel，决定焦点与切换顺序
```

- **Panel 是容器**：只持有 id、矩形、可见性，并把绘制/键层/点击/焦点回调转发给内容。它不知道
  树、日志或文档。
- **Widget 是内容**：`Widget_kind { editor, filetree, output, placeholder }`，实现
  `render(Backend&, Rect, Chrome)`、`key_layer()`、`on_mouse_press()` 以及焦点/可见性回调。
- 编辑器正文的 wrap、滚动条、行号都在 `Editor_view` 内；文件树只是挂在 `files` 面板里的内容。
- 键位分发顺序：pending 续接 → redirect state（M-x/prompt/confirm/fuzzy）→ 面板键层（非编辑器
  焦点时旁路 state/mode）→ base；文本输入只在**普通**非编辑器面板焦点时被吞掉（redirect state
  活跃时 `keyboard_panel()` 返回空，prompt/fuzzy/M-x 仍可输入并绘制 IME 组字）。
- redirect 状态同一时刻最多一个（M-x 也属于该类）：新开 prompt/confirm/fuzzy 会取消/拒绝前一个，
  并丢弃 LSP 弹窗（切换 M-x 时由前一个状态的 `on_exit` 完成取消/拒绝）；`Esc`/`C-g` 取消
  prompt/fuzzy、拒绝 confirm；`Enter` 提交 prompt、确认 confirm（默认 `[y/N]` 即 No），fuzzy 中
  `Enter` 打开选中项、`Esc` 关闭。

## 2. 布局与焦点

默认布局（C++ 构造）：

```
row{
  files(1),                         // 20%
  column(4){ editor(3), output(1) } // 主列 80%，编辑器/输出 75/25
}
```

- 启动时 `files` 可见、`output` 隐藏，**焦点在编辑器**（显式设置，不依赖首个可见面板）。
- `ctrl-shift-b` 切换文件树，`ctrl-shift-o` 切换输出面板；隐藏后面板不占空间，编辑器自动扩展。
- `<f6>` / `shift-<f6>` 在可见面板间循环。
- 布局计算的约束：row/column、权重归一、隐藏叶不占位、每级最小份额 5%（子节点过多时降为 1/N）、
  整数像素边界（无缝隙/重叠）、1px 分隔线只在相邻可见子面板之间绘制。
- Lua 布局规格（显式键，不做“单键推断叶子”）：

```lua
otter.layout.set({
  split = "row",
  children = {
    { panel = "files",  kind = "filetree", weight = 1 },
    { split = "column", weight = 4, children = {
        { panel = "editor", kind = "editor", weight = 3 },
        { panel = "output", kind = "output", weight = 1 },
    }},
  },
})
```

`layout.set` 全量校验（叶子 id 必须存在、kind 必须匹配、权重必须为正有限数（0/负数拒绝）、无重复
id、深度上限 64、根必须是带非空 `children` 数组的 split）后才原子替换布局；失败返回 `false` 并
保留旧布局。若原焦点面板不在新树（或已隐藏）中，焦点移到第一个可见叶子。配置失败**不会**回滚布局
与面板显隐（键位/状态/规则会回滚）。

## 3. 显示

### 3.1 软换行（wrap）

- 默认开启，按**列模型**换行，不依赖字体度量：ASCII=1 列、East Asian Wide=2 列、组合符/零宽=0 列、
  tab 按 tabstop=4 展开；断点优先落在空格/标点，但仅当它位于行宽后 1/4；否则硬断；CJK 逐字可断。
- 每行只处理前 4096 字节（与绘制的长行预算一致），每行最多 1024 个视觉行。
- 脚本接口：`otter.editor.set_wrap(false)` / `otter.editor.wrap()`；命令 `toggle_wrap`（`M-x` 可执行）。
- 关闭后编辑器按列横向滚动，并出现横向滚动条。

### 3.2 滚动条

- 双轴 overlay、自动隐藏、不占文本宽度；命中区为右/下 10px，最小 thumb 24px。
- 纵向位置/页高按**字节比例**（首可见行字节偏移 / 文档字节长度），拖动映射为字节→行，
  不建全局视觉行索引；因此 2 GB 流式文档也不需要全量行扫描。
- 横向仅在 wrap 关闭且内容超宽时出现；内容宽度取“当前可见行最大列宽”的近似值。
- 鼠标与键盘同源：按下命中滚动条时派发 `<scrollbar-vertical|horizontal>` 伪键，拖动派发
  `<scrollbar-drag>`，释放派发 `<mouse-release>`，全部落到 `scrollbar_*` 命令。

### 3.3 主题样式

内置样式由 `render::default_theme()` 提供，`src/render/themes/dark.json` 覆盖；Widget 按**名字**
解析，缺失时回退各自的历史常量。

| 类别 | 样式 id |
|---|---|
| 语法 | `default` `keyword` `string` `comment` `number` `function` `type` `constant` `operator` |
| 诊断 | `diag.error` `diag.warning` `diag.info` `diag.hint` |
| 行号/树/分隔 | `line.number` `line.number.current` `tree.text` `tree.selection` `panel.separator` |
| 滚动条 | `scrollbar.track` `scrollbar.thumb` |
| 图标 | `icon.dir` `icon.source` `icon.doc` `icon.config` `icon.image` `icon.binary` `icon.unknown` |

行号（120/240 灰）与文件树正文（176 灰）、树选中带（半透明蓝）刻意分开，避免侧栏与 gutter 混在一起。

## 4. 文件树与工作区

### 4.1 文件树

- 根目录：`OTTER_ROOT`，否则进程工作目录；根节点本身不画，直接展示其子项。
- 懒加载：目录首次展开才读一遍；目录优先、大小写不敏感排序；忽略名 `{.git, node_modules, target,
  build}`（字面匹配）；隐藏项默认不显示；单目录上限 1 万条（`truncated` 标志）；不跟随目录符号链接。
- 选中按路径保存；`refresh()` 保留展开集合与选中，路径消失时退回最近可见索引。
- 图标按 `精确文件名 → 扩展名 → 类别 → unknown` 解析；默认字形来自 Unifont 覆盖的 BMP 符号。
  `OTTER_ICON_FONT` 指向存在的字体文件时作为**最后一个** fallback 加载（可用 Nerd Font 等 PUA 字形）。
- 面板键层：`j/k/h/l`、方向键、`Enter`、`Esc`、滚轮，以及 `a/A/d/F2/c/m` 六个文件操作；全部可被
  `otter.panel.bind("files", {...})` 覆盖。
- 鼠标：点击任意面板先聚焦它再派发按下事件；文件树行单击即选中并执行（文件打开、目录切换），
  双击不会重复执行。

### 4.2 文件操作

| 命令 | 行为 |
|---|---|
| `file_new` / `file_new_dir` | prompt 输入路径；拒绝覆盖 |
| `file_rename` | prompt 预填当前名；拒绝覆盖；打开中的文档会同步会话路径与监视目标 |
| `file_delete` | 先 confirm；只删空目录，不递归 |
| `file_copy` / `file_move` | prompt 输入目标；目录复制被拒绝 |

Lua 的 `otter.file.*` **直接执行、不弹 prompt/confirm**，由调用方负责交互；失败只写状态栏 notice。

### 4.3 模糊查找

- `ctrl-shift-p` 打开；后台线程递归索引（跳过隐藏项与忽略名，上限 10 万文件），generation 守卫防止
  旧扫描覆盖新结果；`search` 在主线程对快照评分，不持锁。
- 评分：连续命中、路径/词边界、大小写精确、前缀加权；同分按路径排序。
- 弹窗：输入即筛、上下/`ctrl-n/p` 选择、`Enter` 走 `load_file` 保护路径并回编辑器、`Esc` 关闭。

### 4.4 文件监视（打开文档）

- 监听打开文件的**父目录**并按文件名过滤；Linux 用 inotify，其余平台走轮询后端。自写 temp+rename
  由 500ms 忽略窗口吞掉；外部原子保存（temp 重命名到目标）在 inotify 下报告为 `created`，当前不参与
  重载——只有 `modified`/`deleted` 会作用于打开文档。inotify 监听表耗尽（ENOSPC/EMFILE/ENFILE）时
  整体降级为轮询；事件队列溢出（`IN_Q_OVERFLOW`）只标记降级并保留 inotify、请求重读打开文档。
- 150ms 尾部去抖（同路径后事件取代先事件）；保存成功后 500ms 内忽略自写事件。
- 策略：缓冲干净 → 静默重载并尽量恢复光标行列；缓冲脏 → 只发 notice「file changed on disk」；
  文件被删 → notice「file deleted on disk」，保留缓冲与撤销历史，清空会话路径。
- **已展开目录的自动刷新尚未实现**：树的外部增删需调用 Lua `otter.filetree.refresh()`（或重开/
  `set_root` 换根）；没有默认键位，也没有 M-x 刷新命令。

### 4.5 输出面板

- 1 万行上限，淘汰最旧行；`follow-tail` 跟随底部，向上滚动关闭，回到底部或 `scroll_to_bottom`
  恢复；`clear()` 也会重新挂上跟随。
- 首次 `append` 时自动显示面板（一次性，不抢焦点）；一旦显式切换过（或已自动显示过一次），后续
  `append` 不再自动显示（共享 `output_auto_shown_` 闩锁）。`ctrl-shift-o` 或 `otter.panel.hide` 关闭。
- 面板键层：`j/k/方向/滚轮`、`g g` 顶部、`G` 底部、`Esc` 回编辑器。

### 4.6 工作区与内置文件管理器（C-x C-f / C-x C-d / C-x C-p）

- **workspace 是显式的“当前目录”**：初始为 `OTTER_ROOT`（未设置时进程 CWD），所有文件操作从它开始；
  与文件树根分离——`otter.filetree.set_root` 只改树，`otter.workspace.set_root` 同时改 workspace 并
  重挂文件树（树是 workspace 的视图）。
- `ctrl-x ctrl-f`（`open_file`）从 workspace 打开管理器并列出**目录 + 文件**，`Enter` 进目录 / 打开文件；
  `ctrl-x ctrl-d`（`open_directory`）同样从 workspace 打开，但**只列目录**（打开目录本身）；
  `ctrl-x ctrl-p`（`workspace_switch`）打开 workspace 选择器，`Enter` 照常浏览、`ctrl-enter` 把
  当前所在目录设为新 workspace。三种模式共用同一个 redirect 弹层，整个文件系统都可浏览。
- 过滤是**模糊子序列匹配**（与 `file::Fuzzy_finder` 同一 scorer：连续命中、词边界、前缀加权），
  排序为目录优先、组内按分数；`..` 无过滤时置顶、有过滤时移到末尾，保证 `Enter` 作用于键入的匹配项。
  `Backspace`（空过滤时）或 `Alt-↑` 上到父目录；`Esc`/`C-g` 关闭。
- 打开文件走与模糊查找相同的 `load_file` 保护路径（脏/保存中/不可读会拒绝并保持弹层），成功后回到
  打开弹层前的模式状态与编辑器焦点。
- 模型（`file::Browser`）是纯文件系统代码：目录绝对化+规范化、目录优先排序、不可读目录只保留父项，
  与项目文件树解耦（树只服务一个工作区，管理器遍历全盘）。
- Lua：`otter.workspace.root()` / `set_root(path)` / `switch()`。

## 5. Lua API

约定：数组从 1 开始；预期误用返回 `false` / `""` / 空表并写一条 warning，不向 Lua 抛错；
`std::exception` 不越过绑定边界。

| API | 说明 |
|---|---|
| `otter.panel.focus(id)` | 聚焦可见面板；未知或隐藏返回 false（隐藏面板需先 show） |
| `otter.panel.focused()` | 当前焦点 id，无则 `""` |
| `otter.panel.list()` | 按注册顺序返回所有面板 id（含隐藏面板；`<f6>` 循环会跳过隐藏项） |
| `otter.panel.kind(id)` | `"editor"` / `"filetree"` / `"output"`；未知 id 返回 `""` |
| `otter.panel.show/hide/visible(id)` | 显隐与查询；`show` 不抢焦点，`hide` 命中当前焦点时把焦点移到下一个可见面板 |
| `otter.panel.bind(id, table)` | 向该面板键层安装绑定（序列、alias、函数均可） |
| `otter.layout.set(spec)` | 原子替换布局并重算矩形 |
| `otter.layout.toggle/show/hide(id)` | 面板显隐 |
| `otter.layout.resize(id, ratio)` | 调整相对父 split 的份额（0.05 ≤ r ≤ 0.95，需有限值） |
| `otter.layout.panels()` | 有序数组 `{id, x, y, w, h}`，隐藏面板 w/h 为 0 |
| `otter.editor.set_wrap(b)` / `wrap()` | 软换行开关与查询 |
| `otter.workspace.root()` | workspace（当前目录）路径，无则 `""` |
| `otter.workspace.set_root(path)` | 切换 workspace 并重挂文件树；相对路径基于进程 CWD；非目录返回 false 且保留旧值 |
| `otter.workspace.switch()` | 打开 workspace 选择器（`Enter` 浏览、`ctrl-enter` 确认） |
| `otter.filetree.set_root(path)` | 只换文件树根（不动 workspace）；非目录返回 false 且保留旧根 |
| `otter.filetree.refresh/selected/reveal/open/expand/collapse` | 树操作；相对路径基于文件树根（`set_root` 的相对路径基于进程 CWD） |
| `otter.filetree.set_icons(table)` | 合并图标覆盖，坏表整体拒绝。键为精确文件名或扩展名 token（点前缀或已知扩展名，如 `cpp`/`.CPP`）；值为字形字符串或 `{glyph=string, style=<主题样式 id>?}`；多次调用累加、无重置；已知扩展名键按扩展名归类（要按文件名覆盖 `Makefile` 就用裸名） |
| `otter.file.new/rename/delete/copy/move` | 直接文件操作，失败写 notice |
| `otter.file.current_path()` | 当前文档路径，无则 `""` |
| `otter.output.append/clear/scroll_to_top/scroll_to_bottom` | 日志面板 |
| `otter.fuzzy.search(query, max?)` | 返回 `{path, score}` 数组；`max` 默认 50、上限 1000；负数/非数字返回空表并写 warning；`path` 相对树根、以 `/` 连接；索引未就绪或属于旧根（`set_root` 后）均返回空表，直到 `otter.fuzzy.rebuild()` |
| `otter.fuzzy.ready()` / `rebuild()` | 索引状态 / 请求重建 |

## 6. 默认键位

| 键 | 命令 | 作用 |
|---|---|---|
| `ctrl-shift-b` | `toggle_files_panel` | 显示/隐藏文件树并聚焦（显示时） |
| `ctrl-shift-o` | `toggle_output_panel` | 显示/隐藏输出面板（显示时聚焦） |
| `ctrl-shift-p` | `fuzzy_find` | 模糊文件查找 |
| `ctrl-x ctrl-f` | `open_file` | 从 workspace 打开文件（系统对话框仅 `open_file_dialog`，M-x） |
| `ctrl-x ctrl-d` | `open_directory` | 从 workspace 打开目录（只列目录） |
| `ctrl-x ctrl-p` | `workspace_switch` | 切换 workspace（选择器内 `ctrl-enter` 确认） |
| `<f6>` / `shift-<f6>` | `focus_next_panel` / `focus_prev_panel` | 焦点下一个/上一个面板 |
| `ctrl-b` / `ctrl-p` | `move_char_left` / `move_line_up` | 保留 Emacs 语义，未被侧栏或查找占用 |

面板键层（文件树/输出）见 §4.1、§4.5；`Esc` 在任一非编辑器面板中返回编辑器。
面板命令还包括 `focus_files`、`focus_editor`、`output_scroll_up/down/top/bottom`、
`list_next/prev/activate/expand/collapse/parent/scroll_up/scroll_down`，以及文件管理器的
`browser_accept/cancel/choose/up/backspace/next/prev/delete/left/right/home/end/kill_to_end`，均可经 M-x 或
`otter.keymap.bind` 重新绑定。

## 7. 环境变量

| 变量 | 作用 |
|---|---|
| `OTTER_ROOT` | 初始 workspace（同时是文件树与模糊索引的根；默认 CWD） |
| `OTTER_ICON_FONT` | 可选的图标字体 fallback（最后加载） |
| `OTTER_CONFIG` | 指定 init.lua 路径 |
| `OTTER_CONFIG_DIR` | 配置目录（`init.lua` 默认所在；平台默认路径） |
| `OTTER_LOG_LEVEL` / `OTTER_LOG_LEVELS` | 日志根级别 / 按模块覆盖的级别 |
| `OTTER_NO_PLUGIN` / `OTTER_NO_CONFIG` | 测试/裸机启动时跳过内置插件或用户配置 |
| `OTTER_THEME` | 主题 JSON 路径 |
| `OTTER_DEBUG_KEYS` | 调试按键日志 |

面板显隐**没有**环境变量：`OTTER_NO_FILES_PANEL` 已移除，运行时只通过 `otter.panel.*` /
`otter.layout.*` 或对应命令控制。此表只列与本阶段相关的变量，并非环境变量全集（另有字体、
缓存/数据目录、SIMD 等构建与运行变量）。

## 8. 已知限制

- 单文档；无多标签页、终端面板、拖拽分隔条、文件树渲染槽位（阶段 14+）。
- 纵向滚动条 thumb 用字节比例近似，行长分布极不均匀时会有偏差；横向 thumb 用可见行最大列宽的近似。
- 文件删除不递归、无回收站；目录复制被拒绝。
- 已展开目录不随外部变化自动刷新（下一阶段候选）。
- `otter.filetree.set_root` 不会重建模糊索引；在 `otter.fuzzy.rebuild()` 前 `ready()` 为 false、
  `search()` 返回空（索引根不匹配）。
- Lua 配置失败不会回滚面板显隐与布局树；`reload()` 会清理面板键层里指向已消失命令的行。
- Windows/macOS 使用轮询监视后端；仓库内没有阶段 13 的真机验证记录。
- wrap 对超长行只处理前 4096 字节，其余部分不可见（与既有绘制预算一致）；组合符只在硬编码的常见
  块内算 0 列，Indic/Arabic 等块外的组合符按 1 列计（`wrap.h` 记为 v1 限制）。

## 9. 验证

```sh
xmake f -y
xmake build -y
xmake test -y      # 33 个套件（本轮通过状态未提交日志）
```

新增测试套件：`display_map`、`layout`、`focus`、`scrollbar`、`tree`、`list_view`、`icons`、
`file_operations`、`fuzzy`、`output_view`、`watcher`。渲染无关的套件（`layout`、`focus`、`scrollbar`、
`tree`、`icons`、`output_view`、`list_view`）不链接 SDL/freetype。

平台状态：`.github/workflows/ci.yml` 在 ubuntu-24.04 / windows-2022 / macos-14 上运行
`xmake test -y`；仓库内没有阶段 13 的测试日志，无法据仓库确认各平台的实际通过状态（watcher 在
非 Linux 平台走轮询）。
