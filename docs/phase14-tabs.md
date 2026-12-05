# 阶段 14：多标签页 — Tab 模型、标签栏、会话持久化与 Lua 面

本文描述阶段 14 落地后的最终形态：一 Tab 一缓冲的 Tab 模型与开/关/切语义、命令与键位、
关闭确认卡与保存后关闭闩锁、常驻标签栏、按 workspace 的会话持久化，以及 `otter.tab.*` /
`otter.session.*` 绑定、六个钩子和 `tabbar.render` 槽位。阶段 13 文档的多标签页条目
已指向本文。

## 1. Tab 模型与开关（F1）

- **Tab 是一打开缓冲的全部状态**：原来 App 以单例成员持有的四件套（`session_`/`doc_`/
  `editor_`/`viewport_`）搬进 `Tab`，外加每缓冲状态——后台外部变化闩锁、滚动锚点、
  paste/cut/replay 完成跟踪器、流式打开的延迟历史目录、保存后关闭闩锁和单调 tab id。
  声明顺序即析构顺序：viewport/editor 先于它们引用的 doc 死亡。
- App 持有 `tabs_`（`vector<unique_ptr<Tab>>`）与 `active_tab_`；同一时刻恰有一个活跃
  tab，**列表永不为空**——关掉最后一个 tab 会开一个全新的 untitled 接管。编辑流全部穿过
  活跃 tab（命令、钩子、编辑器本体）；watcher 与保存作业按 tab 地址点名，切走后仍作用于
  正确的缓冲。
- **`load_file` 开-或-切**：按文件身份匹配已打开文件（先 `std::filesystem::equivalent`
  解析符号链接/相对路径，再 `watch_key` 归一化键）；命中则切到它的 tab，否则开新 tab
  （替换一个干净的 untitled 占位）。模糊查找、文件树、浏览器、`otter.tab.open` 全部走
  同一条保护路径。
- **切换保留滚动**：tab 失焦（park）时把顶行锚点写进 `Tab::scroll`，切回时把它交还
  `Editor_view::attach`；换缓冲（打开/重载）从头开始。
- **后台外部变化闩锁**：后台 tab 的 watcher 事件只闩锁（`none/modified/deleted`）；
  `modified` 等切回时按阶段 13 §4.4 的策略重放（干净静默重载、脏发 notice），`deleted`
  在事件时刻就清空会话路径并注销监视，notice 等切回再发。重载撞上该 tab 自己的保存/剪切
  作业时保留闩锁，由服务节拍稍后重试。
- 关闭：确认后邻居接管键盘——关闭索引 clamp 到最后一个 tab；关掉活跃 tab 之前的 tab 时
  活跃索引下移、其余表面不动。

## 2. 命令与键位（F2）

命令（M-x 类别 `tabs`）与默认键位：

| 命令 | 默认键 | 作用 |
|---|---|---|
| `tab_next` / `tab_prev` | `ctrl-<tab>` / `ctrl-shift-<tab>` | 下一个/上一个 tab（环绕） |
| `tab_switch:0..7` | `ctrl-1`..`ctrl-8` | 按槽位精确切换 |
| `tab_last` | `ctrl-9` | 最后一个 tab（8 个具名槽位之外的万能跳转） |
| `tab_new` | `ctrl-t` | 新 untitled tab |
| `tab_close` | `C-x k` | 关闭活跃 tab（完整关闭流，见 §3） |
| `tab_reopen` | `ctrl-shift-t` | 重开最近关闭的 tab |

- 命令是键位与 M-x 说话的层；直接接缝 `switch_tab`/`close_tab` 仍是测试驱动的权威。
- **刻意偏离设计文档**：关闭 tab 不用 `ctrl-w`——它在 base 层与插件层都被 `cut_selection`
  占用，改用 `C-x k`。
- `tab_switch` 只注册 0..7 八个槽位；更多 tab 时 `ctrl-9`（`tab_last`）保持可用。

## 3. 关闭确认与会话闩锁（F2）

关闭检查顺序固定：**busy → 脚本否决 → dirty**（`close_tab` 的步骤序，钩子的位置见 §6）。

- **busy 前置拒绝**：剪切/保存作业未完成的 tab 拒绝关闭（状态栏提示，不弹卡）——卡的
  Save 可能在按下很久之后才落地，busy 恒赢；同 tab 的排队重试保存也不会把一次拒绝变成
  确认关闭。
- **脏 tab 关闭卡**：有路径的脏 tab 弹模态动作卡 **Save / Don't save / Cancel**
  （`Esc`/`C-g` 走弹层的 No 即取消；`s`/`d`/`c` 与数字 1..3 也可作答）。
- **untitled 脏 tab 保持纯拒绝**：没有文件可写，卡的 Save 无处落笔（save-as 流程是刻意
  的范围裁剪）。
- **`close_after_save` 闩锁**：用户以 Save 作答时写到该 tab 自己身上，保存完成时
  `service_save` 从结果所属的 owner tab 读闩锁来关 tab（App 不持有指针，别的 tab 的完成
  回调永远关不到它）。生命周期：**写失败闩锁存活**——该 tab 下一次成功保存关闭它（哪怕
  那是后来的一次手动保存）；修订漂移、写后仍有未保存字节、写后 busy 三种情况清闩锁（各带
  一条 notice）；该 tab 再次弹卡时清旧闩锁（新决定覆盖旧决定）；随 tab 死亡。
- **最近关闭列表**：`recently_closed` 是全局去重的 `RecencyLog`（上限 10；重关同一文件
  把路径移到最新位）；空键（不可表示的路径）不记录。
- **`tab_reopen` 条目总是消费**：流式编辑拒绝发生在消费之前（被拒的重开保留条目，作业
  排空后可再试）；条目一旦弹出，打不开的文件报打开失败、已打开的切换（`load_file`），
  连续 reopen 沿列表往回走。

## 4. 标签栏 UI（F3）

- 编辑面板顶部**常驻 28px 条**（`kTabBarHeight`）；正文矩形 = 面板矩形减去条（面板比条
  矮时不产生负高度）。正文渲染与点击命中都从条的下边缘起算。
- 每个 tab 宽度 clamp 到 [80, 200]px；**× 区在 tab 内部**；标题按最终文本测量并省略号
  截断；未保存字节画 `•`（× 字形随之转琥珀色）。可视窗口最多 10 个 tab；当活动 tab
  落在首个窗口之外时，窗口**滑动到活动 tab**（先放活动行，再向前补放得下的行），左侧
  用 `…` 标记隐藏前缀，右侧仅在确实还有后续 tab 时画 `…`；键盘切换后目标始终可见、
  可点击。
- 点击 tab 切换、点 × 关闭；**条内所有按下都被消费**——不穿透到编辑器正文。
- **几何无存储状态**：每次绘制与每次按下前都从活的 `tabs_` 重建（数据行与几何都是），
  resize 或一次关闭落在 draw 与 press 之间也不会把按下重定向到别的 tab；ask 循环内
  handler 关 tab 导致列表收缩时停止而非越界读。
- 状态栏被动段：`<名称>[ •] <i>/<n>`（1-based；`•` = 有未保存字节）。
- 主题键（按名解析，缺键回退历史常量——老主题不至于异色）：`tab.strip.bg`、
  `tab.active.bg`、`tab.title`、`tab.title.active`。

## 5. 会话持久化（F4）

### 5.1 文件与格式

- 位置：`config_dir()/workspaces/<sha256(canonical workspace root)>.json`——**一个
  workspace 一个文件**，切换 workspace 不互相污染；文件名公式与 undo 目录同源
  （canonical 绝对路径 + sha256 短名）。
- **v3 JSON**（阶段 16 起），缩进 2 + 尾换行（可手编、可 diff），**原子写**
  （`write_state_file`）。顶层 `version`（门：接受 2/3，其余整文件拒绝）、
  `workspace_root`（仅供人工检查，恢复不读它）、`focused_pane`、`layout`（panel
  布局树：leaf/panel 或 split/dir/children/weight）、`panes[]`（`id`、`active_tab`、
  `tabs[]`；每行 `path`、`cursor{byte_offset, line, char_col}`、
  `selection{start_byte, end_byte, active}`、`scroll_line`）。v2 文件仍可解析并恢复为
  单窗格。
- **`byte_offset` 是恢复权威**，line/char_col 只是往返诊断（从重开的缓冲重新推导）。
- v3 也写出 untitled 行（空 `path`），恢复为新的 untitled tab；v2 从不写 untitled。

### 5.2 触发

- **节流写**：open / switch / rename（含 save-as 与 untitled 采纳）/ workspace 变更调
  `note_session_change()`，服务节拍里 1s `Throttle` 冲刷（窗口自上次提交起算：上次提交
  已久时，下一次节拍即可冲刷）。
- **立即写**：关闭 tab（崩溃与下次启动之间没有服务节拍，否则下次启动会重开用户刚关的
  tab）、退出、M-x `save_session`（类别 `file`）。
- 节流冲刷静默；显式保存才发 `on_session_saved`（见 §6）。

### 5.3 恢复规则

- 调用点：`main()` 构造完成之后、argv 打开之前（为什么不在构造函数里，见 `main.cpp` 与构造函数注释）。
- **两段式**：先全部打开，再统一落 cursor/selection/scroll——每次 open 都会 park 前一个
  活跃 tab（park 把视图的新鲜锚点写进 `Tab::scroll`），逐行落值会被后面的 open 覆盖。
- **每值 clamp，从不信任**：caret 以 `byte_offset` 为权威并 clamp 到缓冲长度（文件被截断
  时这就是守护）；selection 按 forward-charwise 恢复（写出方从不产生 linewise）；scroll
  clamp 到**稀疏** `known_line_count()`——不为 clamp 把流式文档扫到 EOF。
- 缺失文件整行跳过（log 一条）；损坏/版本不对 → 整个文件丢弃、全新开始；结构完好的行里
  坏字段取默认值——一行手编行拖不沉整个会话。
- `last_active_tab` 按写出列表重映射；命中被跳过的行时保持最后打开的 tab 活跃。
- **恢复不产生副作用**：不污染 recent.json（恢复期间 `note_recent_file` 直接返回）、
  不逐 tab 发 `on_tab_opened`（`on_session_restored` 一次带总数）、恢复自身的打开不把
  session 标脏（throttle 清零，避免启动 ~1s 后的冗余重写）。

### 5.4 开关与环境变量

| 变量 | 作用 |
|---|---|
| `OTTER_NO_SESSION` | 设为非空值全禁（不读不写；空串保持开启）——headless 测试的逃生口 |
| `OTTER_WORKSPACE` | 播种启动 workspace（优先于 `OTTER_ROOT`，再退到 cwd）；只播种初始值，运行时 `C-x C-p` 照常覆盖 |

`otter.session.clear` 删除当前 workspace 的会话文件（不存在也算成功）。

## 6. Lua 面（F5）

约定沿用 workspace 值契约：**预期误用 = 一次 warning + 回退值，从不向 Lua 抛错**；
`std::exception` 不越过绑定边界。索引 0-based，`cursor_line`/`cursor_col` 1-based。

### 6.1 绑定

| API | 说明 |
|---|---|
| `otter.tab.count()` | tab 数 |
| `otter.tab.active_index()` | 活跃 tab 的 0-based 索引 |
| `otter.tab.active()` | 活跃 tab 的 info 表 |
| `otter.tab.list()` | 全部 tab 的 info 行数组 |
| `otter.tab.switch_to(i)` | 切到索引 i；越界/已活跃 false |
| `otter.tab.switch_next()` / `switch_prev()` | 环绕切换（单 tab 时 false——已活跃） |
| `otter.tab.open(path)` | 开-或-切（`load_file` 契约）；相对路径基于文件树根，与 `otter.filetree.open` 一致 |
| `otter.tab.new_untitled()` | 新 untitled tab；流式编辑拒绝时 false |
| `otter.tab.close(i?)` | 完整关闭流（busy 拒绝/否决/脏卡/钩子）；缺省或 nil = 活跃 tab；非数字参数一次 warning |
| `otter.tab.close_all()` | 逐个关闭活跃 tab，**遇到第一个拒绝即停**（脏 tab 弹一张卡、返回 false）；最后一次关闭换入 fresh untitled，循环不可能空转 |
| `otter.tab.reopen()` | 重开最近关闭；无可重开条目时静默 false |
| `otter.session.save()` | 立即写会话文件；成功发 `on_session_saved` |
| `otter.session.restore()` | 与启动同一恢复体；至少一行产出 tab 才 true（门关闭/文件缺失/损坏/无行产出都 false） |
| `otter.session.clear()` | 删除会话文件 |
| `otter.session.path()` | 当前会话文件路径（无 config dir 时 `""`） |

info 行（`otter.tab.list`/`active` 与 `tabbar.render` 的 `tab_info` 同源，不会漂移）字段：
`index`、`path`、`name`、`modified`、`language`、`cursor_line`、`cursor_col`、`is_active`、
`is_untitled`。

### 6.2 钩子

全部沿**焦点文档的 canonical 模式栈**发射；`false` 是唯一停止信号（nil/无返回继续传播），
`on_before_tab_close` 把 false 当否决。

| 钩子 | 触发点 |
|---|---|
| `on_tab_opened(path)` | 新 tab 打开后；untitled 传空串；恢复期间不逐 tab 发（由 `on_session_restored` 覆盖批次） |
| `on_tab_switched(old_index, new_index)` | 活跃 tab 变更后 |
| `on_before_tab_close(path)` | busy 前置拒绝**之后**、脏卡**之前**（否决不会掩盖机械拒绝，用户也不会先答一张注定被拒的卡）；handler 返回 `false` 否决并给一条状态栏提示；卡确认的关闭不再过这里（用户已决定的事否决不了） |
| `on_tab_closed(path)` | 关闭确认之后、tab 资源死亡之前（tab 仍在列表、doc 仍可查询）；**所有关闭路径各发一次**（直接接缝、卡的 Don't save、卡的 Save） |
| `on_session_saved(path)` | 仅显式保存（节流冲刷静默，一秒一次的冲刷不跑脚本） |
| `on_session_restored(count)` | 恢复完成、最终活跃 tab 就位后；`count` 是 handler 所见 tab 数 |
| `on_before_quit()` | `quit` 在 save/busy/streaming 延迟之后、脏检查之前触发；返回 `false` 否决并给一条警告；`quit_forget` 故意绕过（用户显式放弃，否决不能把人困住）；保存完成后的重试会再次触发 |

**handler 可以关 tab**：钩子同步运行 Lua，handler 可经 `otter.tab.close` 关任何 tab。
ask 返回后 `close_tab`/`teardown_tab` 按**单调 `Tab::id`** 重新定位目标（一次 erase+append
之后指针身份不可靠——新 untitled 可能落到回收地址）；正在关闭的 tab 在 `on_tab_closed`
里再被关会被重入闩锁静默拒绝（否则 teardown → hook → teardown 无限递归），关别的 tab
正常嵌套。

### 6.3 tabbar.render 槽位

- 签名 `tabbar.render(tab_info, index) -> string`；`index` 是第二个参数。
- **只替换每 tab 的标题文本**：非空答案替换、该 tab 保留内置 chrome（配色、× 区、`•`、
  点击区、截断都内置）；空/nil/错误/非字符串 → 该帧用内置标题。
- ask 跑在 `tab_bar_items()`（绘制与按下的共同上游）而非 draw 里——两条路径永远不会对
  同一标题产生分歧；非空答案按最终文本重新测量宽度，× 区与省略号保持对齐。
- 只问前 10 个 tab（`…` 后面的从不画标题，问了也是白花钱）。
- **无槽位时零 Lua 开销**：每次重建只做一次名字注册表扫描；有槽位时整个 ask 循环共享一个
  帧级内存守护预算（最坏一次 20ms 停顿/帧，不是每 tab 20ms），预算耗尽后剩余 tab 保留
  内置标题。

## 7. 不做与延后

设计文档当时明确不做（**阶段 16 已补齐前两项**）：

- 拖动排序、split tabs、tab 预览、每 tab 颜色/图标。拖动重排/跨窗格移动/边缘分屏与
  PaneLayout 分屏均由阶段 16 落地（见 `docs/phase16-viewport.md` §5、§8）；tab 预览与
  每 tab 颜色/图标仍不做。

本阶段裁决延后：

- 会话：未保存缓冲的内容快照（恢复即磁盘内容）、`recently_closed` 持久化（重启即失）、
  v1 会话文件转换（从未有过 v1 writer，version 门只为挡外来文件）。
- Lua：从 manifest 生成 `otter.lua` stub、退出否决钩子。
- UI：editor-panel 复合 Widget 重构（标签栏仍由 App 直绘）。

## 8. 验证

```sh
xmake f -y
xmake build -y
xmake test -y      # 38 个套件（本轮通过状态未提交日志）
```

新增套件：`tabs`、`session`（headless app 循环测试，链 SDL3 但跑 dummy 驱动、不开窗口）——tab 开关/切换/关闭/
标签栏数据、会话文件往返与恢复规则；`script` 套件覆盖 `otter.tab.*`/`otter.session.*`
与钩子契约。

平台状态：`.github/workflows/ci.yml` 在 ubuntu-26.04 / windows-2022 / macos-26 上运行
`xmake test -y`；仓库内没有阶段 14 的测试日志，无法据仓库确认各平台的实际通过状态。
