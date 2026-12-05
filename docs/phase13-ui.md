# 阶段 13：UI 视图层、文件树与 Lua 集成

本文描述阶段 13 落地后的最终形态：Panel 容器 / Widget 内容的视图模型、可配置 wrap 与滚动条、
文件树与工作区功能、Lua 绑定、默认键位、主题样式以及已知限制。

## 1. 分层与所有权

```
Document ── Editor（buffer 级：undo/寄存器/编辑引擎）
                 └ Editor 的 view slots（每视图的光标/选区）
Editor_view（视口级）── Viewport（行文本缓存）── Display_map（视觉行/锚点/横向偏移）
                          └ 像素、绘制、命中
Panel（id + rect + visible + unique_ptr<Widget>）
  ├ Editor_view     kind = editor
  ├ File_tree_view  kind = filetree
  ├ Output_view     kind = output
  └ Placeholder_view kind = placeholder
App：文档、编辑器、脚本引擎、LSP、状态栏、浮层
Focus_manager：持有 Panel，决定焦点与切换顺序
```

（阶段 16 前置重构：`Viewport`/`Display_map`/渲染缓存归 `Editor_view`，光标/选区按
view slot 存在 `Editor`；详见 `docs/phase16-viewport.md`。）

- **Panel 是容器**：只持有 id、矩形、可见性，并把绘制/键层/点击/焦点回调转发给内容。它不知道
  树、日志或文档。
- **Widget 是内容**：`Widget_kind { editor, filetree, output, placeholder }`，实现
  `render(Backend&, Rect, Chrome)`、`key_layer()`、`on_mouse_press()` 以及焦点/可见性回调。
- 编辑器正文的 wrap、滚动条、行号都在 `Editor_view` 内；文件树只是挂在 `files` 面板里的内容。
- 键位分发顺序：pending 续接 → redirect state（M-x/prompt/popup/fuzzy）→ 面板键层（非编辑器
  焦点时旁路 state/mode）→ base；文本输入只在**普通**非编辑器面板焦点时被吞掉（redirect state
  活跃时 `keyboard_panel()` 返回空，prompt/fuzzy/M-x 仍可输入并绘制 IME 组字）。
- redirect 状态同一时刻最多一个（M-x 也属于该类）：新开 prompt/popup/fuzzy 会取消/拒绝前一个，
  并丢弃 LSP 弹窗（切换 M-x 时由前一个状态的 `on_exit` 完成取消/拒绝）；`Esc`/`C-g` 取消
  prompt/fuzzy、拒绝 popup；`Enter` 提交 prompt、确认 popup（默认 `[y/N]` 即 No），fuzzy 中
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
- 点击非编辑器面板即获得键盘焦点，聚焦面板顶边绘制 2px 强调条（主题样式 `panel.focus`）；
  滚轮在聚焦面板内滚动该面板（文件树按行、输出按行、M-x/fuzzy/browser 各自的翻页）。
  文件树里**单击文件**会在编辑器打开它，但**焦点留在文件树**（连续点击/滚轮不丢焦点）；
  模糊查找、open_recent 等其他打开路径仍把焦点交回编辑器。
- 拖动分隔线可调整相邻两个面板的份额：按下点距分隔线 ±3px 即开始拖拽，只改这两个子节点的权重、
  保持二者总份额不变，并受 5% 最小份额约束；鼠标松开或离开窗口即结束。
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
  tab 按 `tab_width`（默认 4）展开；断点优先落在空格/标点，但仅当它位于行宽后 1/4；否则硬断；CJK 逐字可断。
- 每行只处理前 4096 字节（与绘制的长行预算一致），每行最多 1024 个视觉行。
- 脚本接口：`otter.editor.set_wrap(false)` / `otter.editor.wrap()`；命令 `toggle_wrap`（`M-x` 可执行）。
- 关闭后编辑器按列横向滚动，并出现横向滚动条。

### 3.2 空白与 Tab 渲染

- 绘制层从不把原始 `\t` 交给字体栈：等宽字体没有该字形，fallback 会画出方框控制符（Unifont 的 `HT`）。
- 默认（whitespace 关闭）把 Tab 按 `tab_width` 展开成空格；换行、光标、选区、点击命中共用同一份展开结果，
  因此光标/选区永远与看到的文本对齐。`tab_width` 默认 4，可用 `otter.editor.set_tab_width(1..32)` 配置。
- 外部配置参考 vim `list`/`listchars` 与 emacs `whitespace-mode`：
  `otter.editor.set_whitespace(true)` 打开默认标记（tab `→`、trail `·`、eol `$`）；
  或用表逐项配置 `{ tab, trail, eol, space }`，值是**恰好一列宽**的字符串（`false`/`nil` 关闭该项），
  未知键/非一列宽的值整表拒绝。`otter.editor.whitespace()` 返回当前配置或 `false`（默认）。
- trail 只作用于行尾（换行产生的视觉行中段不加标记），eol 追加在最后一个字符之后，不属于光标可寻址文本。

### 3.3 滚动条

- 双轴 overlay、自动隐藏、不占文本宽度；命中区为右/下 10px，最小 thumb 24px。
- 纵向位置/页高按**字节比例**（首可见行字节偏移 / 文档字节长度），拖动映射为字节→行，
  不建全局视觉行索引；因此 2 GB 流式文档也不需要全量行扫描。
- 横向仅在 wrap 关闭且内容超宽时出现；内容宽度取“当前可见行最大列宽”的近似值。
- 鼠标与键盘同源：按下命中滚动条时派发 `<scrollbar-vertical|horizontal>` 伪键，拖动派发
  `<scrollbar-drag>`，释放派发 `<mouse-release>`，全部落到 `scrollbar_*` 命令。

### 3.4 主题样式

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

#### 4.1.1 右键菜单（context menu）

- 触发：**右键按下**（`<mouse-right>`，树键层的默认行，可被 `otter.panel.bind("files", {...})` 重绑；
  ctrl- 变体照常可绑）。右键按下会先把焦点移到指针下的面板（编辑器也聚焦——`<mouse-right>` 永远到达
  指针下面板键层，不会从陈旧焦点漏到别的面板）；接缝处静默消费，内容带外静默忽略。
- 卡片锚点：**开菜单瞬间捕获的指针位置**（开菜单后移动指针不会拖动卡片；越界时钳制在内容带内）。右键按下时
  若菜单已开：先消费这次按下（命中行执行、行带外关闭，**不再重开**）；左键按下同样先消费（行内执行、行带外
  关闭且不穿透到底下表面）。`Esc` 关闭；方向键/数字键照常。
- 行来源：`otter.filetree.action(name, fn, opts)` 注册的行按注册序过滤生成（`opts.for` =
  `"any"`/`"file"`/`"dir"`/扩展名 token，kind 词区分大小写；保留词的大小写变体按疑似笔误拒绝），
  fn 收到 info 表 `{path, name, is_dir, is_symlink, expanded, depth}`。菜单行是一次性的：卡片离场即从
  ActionRegistry 擦除；超 9 行截断（1s 限频告警）。
- 内置默认（`builtin/filetree_menu.lua`，随内置资产载入；**`OTTER_NO_PLUGIN` 一并抑制**；用户配置同名
  注册即覆盖）：`Open`（目录：切换展开）／`Reveal`（文件：选中并滚入视野）／`Copy path`（任意行：
  `otter.clipboard.set` 写系统剪贴板）。
- 无脚本引擎或注册表为空时：右键是**静默无操作**（面板键层的 `<mouse-right>` 默认行仍在，C++ 与
  Lua 双源镜像）。

### 4.2 文件操作

| 命令 | 行为 |
|---|---|
| `file_new` / `file_new_dir` | prompt 输入路径；拒绝覆盖 |
| `file_rename` | prompt 预填当前名；拒绝覆盖；打开中的文档会同步会话路径与监视目标 |
| `file_delete` | 先 popup（模态卡片）；只删空目录，不递归 |
| `file_copy` / `file_move` | prompt 输入目标；目录复制被拒绝 |

Lua 的 `otter.file.*` **直接执行、不弹 prompt/popup**，由调用方负责交互；失败经 `otter.message.post("error", ...)` 走消息中心（见 `docs/notifications.md`）。

状态栏中间是**消息槽**：一次性事件（保存成功/失败、打开失败、文件操作结果）走消息中心，按级别着色并带图标（✓ / ⓘ / ⚠ / ✕），success/info 3 s、warn 6 s 自动消失，error 粘性需 Esc 关闭；命令行输入或粘贴/替换期间计时暂停；同文本去重显示 ×N。实时状态（`Searching... N hits`、`Saving... N%`）仍是普通状态文本，不排队。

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
- 多标签页（阶段 14 F1）：每个标签页各注册一个 watch。**后台标签页**的事件只闩锁：`modified` 等切回时按上面
  的策略重放（干净则静默重载，脏则 notice）；`deleted` 当场清空会话路径并注销，notice 等切回再发。重载若
  碰上该标签页自己的保存/剪切作业则保留闩锁，由服务节拍稍后重试。`watched_path()` 仍是**活跃**标签页的键
  （测试接缝）；后台标签页的改名/另存不会改写它。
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
- 打开文件走与模糊查找相同的 `load_file`：不可读、或**活跃**标签页正在流式编辑（渐进粘贴/撤销重放）会拒绝
  并保持弹层；成功后在该文件的新标签页打开（已打开则切到它的标签页，见阶段 14 F1），回到打开弹层前的
  模式状态与编辑器焦点。保存中或剪切作业不再拒绝：它们写的是自己标签页的缓冲。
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
| `otter.editor.set_tab_width(n)` / `tab_width()` | Tab 停位列数（1..32，默认 4） |
| `otter.editor.set_whitespace(spec)` / `whitespace()` | 空白标记：`false`（默认，Tab 展开为空格）/ `true`（`→`、`·`、`$`）/ `{tab,trail,eol,space}`；标记须恰好一列宽 |
| `otter.editor.configure({padding={top,bottom,left,right}})` | 文字四周留白（像素 0..400，默认 40/10/40/0；省略字段保持当前值，`right` 收窄换行列宽；坏字段整次拒绝） |
| `otter.workspace.root()` | workspace（当前目录）路径，无则 `""` |
| `otter.workspace.set_root(path)` | 切换 workspace 并重挂文件树；相对路径基于进程 CWD；非目录返回 false 且保留旧值 |
| `otter.workspace.switch()` | 打开 workspace 选择器（`Enter` 浏览、`ctrl-enter` 确认） |
| `otter.filetree.set_root(path)` | 只换文件树根（不动 workspace）；非目录返回 false 且保留旧根 |
| `otter.filetree.refresh/selected/reveal/open/expand/collapse` | 树操作；相对路径基于文件树根（`set_root` 的相对路径基于进程 CWD） |
| `otter.filetree.set_icons(table)` | 合并图标覆盖，坏表整体拒绝。键为精确文件名或扩展名 token（点前缀或已知扩展名，如 `cpp`/`.CPP`）；值为字形字符串或 `{glyph=string, style=<主题样式 id>?}`；多次调用累加、无重置；已知扩展名键按扩展名归类（要按文件名覆盖 `Makefile` 就用裸名） |
| `otter.filetree.action(name, fn, opts?)` | 注册右键菜单行：`opts.for` = `"any"`(默认)/`"file"`/`"dir"`/扩展名 token（`.lua`/`lua` 等价）；kind 词区分大小写（`Dir` 等保留词的大小写变体按疑似笔误拒绝）；fn 收到 `{path, name, is_dir, is_symlink, expanded, depth}`；校验整次先于写入，同名注册原地替换；行一次性（卡片离场即擦除），超 9 行截断 |
| `otter.file.new/rename/delete/copy/move` | 直接文件操作，失败写 notice |
| `otter.file.current_path()` | 当前文档路径，无则 `""` |
| `otter.clipboard.set(text)` | 写系统剪贴板；失败（无编辑会话或剪贴板服务不可用）返回 false 并写 warning（读侧无 Lua API：粘贴路径在 C++ 侧） |
| `otter.output.append/clear/scroll_to_top/scroll_to_bottom` | 日志面板 |
| `otter.fuzzy.search(query, max?)` | 返回 `{path, score}` 数组；`max` 默认 50、上限 1000；负数/非数字返回空表并写 warning；`path` 相对树根、以 `/` 连接；索引未就绪或属于旧根（`set_root` 后）均返回空表，直到 `otter.fuzzy.rebuild()` |
| `otter.fuzzy.ready()` / `rebuild()` | 索引状态 / 请求重建 |
| `otter.lsp.register_server(name, spec)` | 注册/替换语言服务器（同名替换）：`{language_id, command, extensions, filenames, patterns, args}`。匹配优先级：`filenames` 精确基名 → `patterns` glob 路径（`*` 不跨 `/`，`**` 跨目录；无 `/` 的模式匹配基名）→ `extensions`。均大小写不敏感，因此 `xmake/**` 可以覆盖整棵 xmake 脚本树 |
| `otter.lsp.client_for(path)` | 该路径会使用的服务器名，无则 `nil` |
| `otter.lsp.diagnostics(path)` / `error_count(path)` / `warning_count(path)` | 诊断查询 |

### 5.1 给 xmake.lua 配置 Lua LSP

xmake 没有独立 LSP；提示依赖 `lua-language-server` + xmake 的 API 定义（xmake 本身不附带
`---@meta` stub，需要一份 stub 目录，`Lua.workspace.library` 指向它）。

内置 LuaLS 用 `--configpath=<安装目录>/types/config.lua` 提供 `otter.*` 类型；该 configpath
在 LuaLS 里优先级最高，`.luarc.json` 的 `workspace.library` 会被它遮住。所以给 `xmake.lua`
单独注册一个同名服务器实例即可（不影响其他 `.lua`）：

```lua
-- init.lua
otter.lsp.register_server("xmake-lua", {
  language_id = "lua",
  filenames = { "xmake.lua" },          -- 精确基名，优先于 ".lua"
  patterns = { "xmake/**" },            -- 整个 xmake/ 子树（含 targets/*.lua）
  command = "lua-language-server",
  args = { "--configpath=" .. os.getenv("HOME") .. "/.config/otter/xmake-luals.lua" },
})
```

```lua
-- ~/.config/otter/xmake-luals.lua（被 --configpath 读取）
return {
  runtime = { version = "Lua 5.4" },
  workspace = {
    library = { "/path/to/xmake-lua-stubs" }, -- 存放 xmake API 的 ---@meta stub
  },
  diagnostics = {
    -- 没有 stub 时至少先压掉 undefined-global；有 stub 后可删掉
    globals = { "target", "option", "rule", "package", "add_files", "set_kind" },
  },
}
```

stub 目录里每个文件用 `---@meta` 声明。xmake 的 `path` 不是 Lua 标准库，必须把模块
本身也声明出来（只写 `function path.join()` 仍会报 `undefined-global path`）；`os`/`table`/
`string`/`io` 标准库里已有，补声明扩展函数即可：

```lua
---@meta xmake
---@class xmake.path
path = {}

---@param name string
---@param kind? string
---@return table
function target(name, kind) end
---@param files string|string[]
function add_files(files) end
---@param kind string
function set_kind(kind) end
```

配置后打开 `xmake.lua`：`otter.lsp.client_for("<project>/xmake.lua")` 返回 `"xmake-lua"`，
LuaLS 按该配置启动；补全/悬停来自 stub，真实诊断来自 LuaLS。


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
| `<f12>` | `lsp_goto_definition` | 跳转到定义 |
| `/`（normal） | `search` | 命令行走在**状态栏那一行**（不再单独占一行、不压缩编辑器）；文档内搜索（`n`/`N` 下一个/上一个；提示内 `↑`/`↓` 召回历史；整词/正则开启时提示标题显示 `Search: (whole word)` / `Search: (regex)` / `Search: (regex, whole word)`） |
| `ctrl-o` / `ctrl-i`（normal）、`alt-<left>`（base） | `nav_back` / `nav_forward` | 在跳转历史中后退/前进（当前来源：LSP 跳转定义）；跨文件时重新加载目标文件；`lsp_nav_back` 保留为 `nav_back` 的别名 |

面板键层（文件树/输出）见 §4.1、§4.5；`Esc` 在任一非编辑器面板中返回编辑器。
面板命令还包括 `focus_files`、`focus_editor`、`output_scroll_up/down/top/bottom`、
`list_next/prev/activate/expand/collapse/parent/scroll_up/scroll_down`，以及文件管理器的
`browser_accept/cancel/choose/up/backspace/next/prev/delete/left/right/home/end/kill_to_end`，均可经 M-x 或
`otter.keymap.bind` 重新绑定。

### 搜索 / 选择 / 替换

| 命令 | normal 键 | 作用 |
|---|---|---|
| `search` | `/` | 在状态栏命令行打开搜索提示；输入停顿后（默认 150 ms，`otter.search.set_debounce` 可调，0 表示同事件立即扫描）从当前光标处重扫并选中最近的匹配，连续输入只在停顿后扫描一次；Enter 立即提交并跳过待触发的防抖；查询为字面量（无正则；smart case：查询含大写字母时区分大小写，否则 ASCII 大小写不敏感）；提示内 `↑`/`↓`（或 `ctrl-p`/`ctrl-n`）召回搜索历史，Esc 取消并把光标恢复到搜索起点；搜索历史跨会话持久化，重启后可用 `↑` 召回 |
| `search_next` / `search_prev` | `n` / `N` | 选中下一个/上一个匹配，末尾自动回绕 |
| `search_select_all` | `g s` | 选择模式：为每个匹配建立一个多选（上限 10,000，超出时在状态栏说明） |
| `search_whole_word` | — | 切换整词搜索（字面量与正则同一规则：匹配两侧不能是 ASCII 字母/数字/下划线）；对当前搜索立即重算；开启期间搜索与替换提示的标题带 `(whole word)` 标记，避免粘性状态静默生效 |
| `search_clear` | `g c` | 清除活动搜索（保留当前选区；`n`/`N` 之后会提示无活动搜索） |
| 非当前匹配高亮 | — | 实色 `search.match` 样式（默认暗琥珀，非半透明），当前命中保持选区色；随编辑即时刷新 |
| `search_regex` | — | 切换 PCRE2 正则搜索（状态栏提示 `Regex search: on/off`，提示标题显示 `(regex)`）；对当前搜索立即重算。正则按**字节**匹配。替换模板支持反向引用：`\0` 整个匹配、`\1`…`\9` 捕获组（未参与匹配的组展开为空、超出组数的槽保持字面量、`\\` 为字面量反斜杠；字面量搜索模式下替换文本不做展开） |
| `replace` | `g r` | 打开替换提示（`↑`/`↓` 召回历史替换文本），替换当前选中的匹配并跳到下一个 |
| `replace_all` | `g R` | 打开替换提示，一次替换所有匹配（单个 undo 组） |

匹配在每次导航/替换时从当前文档重新计算，编辑后不会残留过期区间；替换全部通过
`apply_replacements` 作为一个撤销步骤提交。空查询/无匹配只更新状态栏，不改变选择。
搜索状态在打开另一个文件时清空。

### 面板生命周期（S1）

| API | 说明 |
|---|---|
| `otter.panel.create(id, kind)` | 以内置 kind 创建新面板：`"filetree"`（共享文件树模型）、`"placeholder"`（id 作为居中标签）；`"editor"`/`"output"` 是单例，重复创建失败 |
| `otter.panel.unbind(id, seq)` | 移除面板键层中的一条绑定（可删除 `default_keys.lua` 的默认行） |
| `otter.panel.destroy(id)` | 仅可销毁脚本创建的面板；内置三面板（editor/files/output）受保护。销毁时从布局树移除该叶并折叠单子节点，焦点按 hide 规则迁移。面板对象**同步脱离注册表、延迟到帧缝才析构**（run()/pump 的 reap 点），因此渲染/回调可安全销毁自身所在面板 |
| 布局引用 | 新面板创建后处于**未放置**状态（rect 为空 = 不可见），在 `otter.layout.set` 的 spec 里引用其 id 即可放置 |

已知限制：面板键层（`otter.panel.bind` 行）不参与配置回滚（布局/可见性/焦点/脚本面板已入快照）；`ScriptEngine::reload()` 会清理命令已随代际消亡的层行。

### otter.history（线性历史）

| API | 说明 |
|---|---|
| `otter.history.nav.list()` | 返回 `{cursor, items={{path,line,character}...}}`，按旧→新排列 |
| `otter.history.command.recent(n)` | 最近通过 M-x 执行的命令名（新→旧，默认 20） |
| `otter.history.search.recent(n)` | 最近搜索词（新→旧） |
| `otter.history.replace.recent(n)` | 最近 `{find, replace}` 对（新→旧） |
| `otter.history.recent.files(n)` | 最近打开的文件（新→旧，默认全部） |
| `otter.history.recent.open(i)` | 打开第 i 个最近文件（0 = 最新），走未保存改动确认 |
| 命令 `open_recent` | 切换到最近打开过的**另一个**文件（可绑定为 `alt-tab` 式操作） |
| `clear_nav` / `clear_command` / `clear_search` / `clear_replace` / `clear_recent` | 清空并立即写回磁盘 |
| `set_nav_max_size` / `set_command_max_size` / `set_search_max_size` / `set_replace_max_size` / `set_recent_max_size` | 调整上限并立即裁剪 |

**大变更文本引用化（2026-11-14，记录格式 v2）**：undo 记录里超过 4 KiB 的 change 文本不再内联——
record 载荷携带 (offset,len) 引用，字节落 undo 目录的 append-only `payloads.bin`（>1 MiB 的载荷
分块流式读取、整块不进缓存；读缓存 LRU 上限 `otter.option.history_cache_bytes`，默认 32 MiB）。
崩溃顺序契约：payload 字节先于引用它的 WAL 记录可见（flush 先 store 后 WAL）；撕尾语义与 WAL
一致——replay 按文件真实大小校验引用，字节丢失的记录连同其后全部丢弃（历史回退到基准，文档内容
不受影响）；格式就地变更，无迁移路径（未发行过旧布局，外来记录过不了 CRC，打开即重置）。payloads.bin 随 save-as 目录搬迁自动移动；
RAM journal 保持全内联、首次保存随迁。undo 历史的内存占用从此与删除文本量无关（树里只有元数据）。

寄存器（2026-11-14，会话级）：paste 命令读编辑器内置的 unnamed 寄存器而非系统剪贴板——
`copy_selection`/`yank_line` 写 `"`+`"0`；跨行/linewise 删除移位进 `"1`-`"9`（`"1` 最新），
单行内删除落 `"-`；undo/redo 不动寄存器。系统剪贴板只在 `otter.option.clipboard_sync(true)`
时镜像显式 copy/cut（默认关——128 MiB 大剪切实测曾把 SDL UTF-16 转换撑到 2.88 GiB），
超过 `otter.option.clipboard_max_bytes(n)`（默认 8 MiB）跳过并状态栏提示。寄存器大文本
（>4 KiB）同样溢出进 payloads.bin（寄存器只存引用，paste 按需物化）——128 MiB 级剪切的常驻
内存从多份全量拷贝降到零常驻。

正则搜索的超时通过 Lua 配置：`otter.search.set_timeout(100)`（1..10000 ms，默认 100）；解释器路径经 PCRE2 callout 在回溯期间中止匹配，JIT 路径由 match/depth 上限约束；超时状态栏提示且不会执行替换。实时搜索防抖通过 `otter.search.set_debounce(150)` 配置（0..10000 ms，默认 150；0 表示同一事件内立即扫描），Enter 提交不受防抖影响。编辑文档**不会**逐次重扫全文：改动只把已有匹配标记为过期（可见窗口的高亮仍按当前字节即时重算），停顿约 300 ms 后才重跑一次整篇扫描；Enter 与搜索模式切换会立即重扫；`n`/`N` 不读过期偏移，而是从光标处做**有界窗口扫描**（每次 4 MiB，命中即跳），过期结果由空闲重扫在后台刷新。因此跳转偏移始终对应屏幕上的字节，而大文件上按一次 `n` 不会重扫全篇。正则模式用 `otter.search.set_regex(true)` 或 M-x `search_regex` 切换。

持久化文件：`<data_dir>/navigation.json`、`recent.json`、`command_history`、`search_history`、`replace_history`（原子写；损坏时按空历史加载；替换对的字段做 tab/换行转义）。
跳转历史来源：LSP 跳转定义和 `/` 搜索落点（`n`/`N` 不算跳转）。`nav_back` / `nav_forward` 为 normal 模式 `ctrl-o` / `ctrl-i`，base 层 `alt-<left>` 也可回退；回溯本身不会再产生新条目。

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

- 多标签页已在阶段 14 落地（Tab 模型、命令/键位、关闭确认卡、标签栏、会话持久化、
  `otter.tab.*`/`otter.session.*` 与钩子），见 `docs/phase14-tabs.md`。无终端面板；
  文件树渲染槽位（`filetree.render`）已在阶段 14 后落地：渲染遍历中对视口内每行提问，
  非空回答只替换行名文本（截断按最终文本重排），空回答/nil/报错保留内置行名。
- 纵向滚动条 thumb 用字节比例近似，行长分布极不均匀时会有偏差；横向 thumb 用可见行最大列宽的近似。
- 文件删除不递归、无回收站；目录复制被拒绝。
- 已展开目录随外部变化自动刷新（watcher→`Tree::refresh_node`，阶段 14 后落地；
  根钉住、64 目录 LRU 帽、折叠子树不监视）。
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
