# 阶段 16：Viewport 分屏

阶段 16 的目标是把 per-view 状态（光标/选区/滚动/换行/渲染缓存）从 per-buffer 状态
（Document/undo/LSP）中拆出，让同一 Buffer 的第二个独立 Viewport 可直接实例化。
本文记录模型重构与随后落地的全部分屏功能。

## 1. 分层

```text
Tab（buffer 级）
  ├ file::File_session
  ├ document::Document
  ├ editor::Editor
  │     ├ undo journal / 寄存器 / 编辑、粘贴、回放作业
  │     └ view slots[]：每个视图一套 Selection（光标 + 锚点 + desired_col）
  ├ LSP latch / 补全 tracker
  └ Visual_row scroll            // 槽 0 的已保存锚点（单窗格）

ui::Editor_view（视口级，单实例）
  ├ editor::Viewport             // 行文本窗口 + first_line + visible_rows
  ├ editor::Display_map          // 视觉行锚点 + wrap 缓存 + 横向偏移
  ├ 像素缓存（caret/gutter/scrollbar/search highlights）
  └ view_slot_                   // 本视图读取 Editor 的哪个光标槽
```

- **per-buffer**：文档、undo、寄存器、LSP、语法 parse（仍按 `Tab::id` park）。
- **per-view**：光标/选区、行缓存、滚动锚点、wrap 宽度、渲染缓存。
- `App` 仍只有一个 `editor_view_`；`editor_view_->viewport()` 就是活动视图的行缓存，
  `App::viewport()` 转发到它（测试 API 不变）。

## 2. Editor 视图槽

`editor::Editor` 仍是 buffer 级引擎，只把光标/选区变成槽位表：

| API | 语义 |
|---|---|
| `view_count()` | 槽数量（至少 1） |
| `create_view()` | 克隆当前槽的 selections（分屏从当前光标开始），返回新槽并设为活动 |
| `destroy_view(id)` | 槽 0 永不可销毁；销毁 = 留墓碑（条目保留、selections 清空），**槽 id 永不移动** |
| `set_active_view(id)` | 越界忽略；命令/编辑只作用于活动槽 |
| `selections(id)` / `cursor(id)` | 只读查询任意槽；未知槽安全回退 |
| `reset()` | 文档整体替换时重置**每个**槽的 selections |

- 槽 0 是默认/单窗格槽；单窗格始终使用 0，行为与重构前逐字节一致。
- 槽位状态随 Tab 存续：Pane 切走再切回同一 Tab 不需要 save/restore 拷贝。这比
  “Tab 保存、Pane 恢复”的双向同步更简单，也是本重构的优化点。
- 后台操作（`apply_workspace_edits`、session 写出、restore、watcher adopt）继续走无参
  `cursor()/selections()`，即该 Tab 最后活跃的槽位。
- 槽 id 永不移动（墓碑语义），Pane→slot 映射永远有效；关闭的 Pane 把槽 id 还给 App 的
  free list，复用时 `copy_view_state` 从分割父窗格重克隆状态，墓碑不复活旧光标。每个
  Tab 的槽数上限 = 窗格上限（16），不再随分屏/关闭循环增长。

## 3. Viewport 所有权

- `editor::Viewport` 从 `Tab` 移到 `ui::Editor_view`：行窗口、`first_line`、`visible_rows`
  都是视口状态。
- `Viewport::rebind(doc)` 换文档时清空缓存并重置滚动（旧字节的文本不能残留）。
- `Editor_view::attach(doc, editor, view_slot, scroll)` 先 `rebind`，再
  `Display_map::rebind` 按保存的锚点落位。
- `Editor_view::on_document_change` 先失效 viewport，再失效 Display_map；App 的文档监听器
  不再对后台 tab 调 `viewport.on_change`——只有活动视图持有行缓存。

## 4. 会话与脚本兼容

- **session v3**：写出完整 panel layout 树、每个编辑窗格的 id/active_tab/标签列表，
  以及每窗格每标签的游标、选区、滚动；`focused_pane` 记录焦点。恢复时重建额外
  Editor pane、校验并应用布局、按路径去重共享 Buffer、恢复各窗格的 tab/active/游标，
  未保存的 untitled 行也保留（`Tab::restored_placeholder` 防止被后续 open 的占位规则
  吞掉）。
- v2 文件仍可解析并恢复为单窗格（向后兼容）。
- `otter.editor.*` / `otter.tab.*` 语义：都以**焦点窗格**的活动 tab/当前 view slot 为准。
- 每窗格滚动锚点保存在 `Editor_pane::scroll_by_tab`（按 tab id）；焦点窗格的锚点同时
  写 `Tab::scroll` 以兼容 v2/单窗格路径。

## 5. 已落地的分屏操作（C-w）

NORMAL 模式下 `C-w` 是窗口前缀（insert/visual 的 C-w 剪切不变）：

| 键 | 命令 | 行为 |
|---|---|---|
| `C-w v` | `window_split_right` | 当前窗格左右分割，新窗格在右 |
| `C-w s` | `window_split_down` | 当前窗格上下分割，新窗格在下 |
| `C-w h/j/k/l` | `window_focus_*` | 按几何方向聚焦最近窗格（错轴距离加权） |
| `C-w w` | `window_next` | 循环聚焦编辑窗格 |
| `C-w q` / `C-w c` | `window_close` | 关闭当前窗格（最后一个/主窗格拒绝） |

另有 `window_split_left` / `window_split_up`（M-x 可达，布局把新窗格放在前）。
每个窗格有独立的 `Editor_view`（行缓存/锚点/wrap/滚动条/搜索高亮）、自己的
`Editor` 视图槽和**自己的标签列表/活动标签**：

- 新窗格复制当前窗格的标签列表与活动项（同一 Buffer 的第二个视图）。
- 打开文件进入焦点窗格：该窗格已有此 Buffer 就切换，别的窗格有则在这里加第二个
  视图（共享 Document/undo/LSP）。
- 关闭标签只从当前窗格移除；仍有其他窗格显示的 Buffer 不会被销毁。
- Tab 命令 / `otter.tab.*` / 状态栏段都以焦点窗格的列表为准。
- `tabbar.render` 只对焦点窗格求值；其他窗格保留内置标题。
- 每个可见窗格用自己的 Buffer 构建独立的 syntax/Lua/LSP 属性树：绘制时单一
  `Syntax_engine` 在可见 Buffer 间 park/resume 切换，绘制结束停回焦点 Buffer。
- 一个窗格编辑时，同一 Buffer 的其他窗格 view slot 的光标/锚点按 change 偏移
  （`Editor::adjust_inactive_views`）。
- 窗格最多 16 个、布局嵌套深度先拒绝（深度上限 8）；分割前按 20 字符/4 行做最小尺寸检查。
  主窗格（槽 0，id `editor`）不可关闭：它锚定外壳（`editor_view_`/会话主窗格），关闭会让
  这些读取悬垂。空的主窗格自动以新的 untitled 缓冲补充，永不空置。
- **Tab 拖拽**：在标签栏按下后移动超过 4px 进入拖拽；同窗格标签栏内释放 = 重排；
  拖到另一窗格的标签栏/正文 = 移动标签（目标已有该 Buffer 则只切换视图）；
  拖到目标窗格边缘 20% 区域 = 以该标签新建分屏（左/右/上/下）。拖拽状态 App 所有
  （Wayland motion 无可靠按键位）；拖动中绘制落点预览：重排为插入线，移动/分屏为
  目标区域半透明填充 + 2px 边框。
- **流式作业视图亲和**：渐进粘贴与历史回放的 `stream_view_` 记录发起槽位；每帧
  `advance_*`/`finish_paste` 用 guard 临时切到该槽，焦点移到同 Buffer 另一个 Pane
  也不会把字节/光标写进错误视图。

## 6. ViewportGroup（可选同步滚动）

- `viewport_sync_toggle` 命令在开/关之间切换，状态栏提示 `Pane scrolling
  synchronized` / `Pane scrolling released`。
- 开启时，每个改变焦点视图滚动的命令（`scroll_line_*`、`scroll_half_*`、
  `view_center`、`scrollbar_*`、`scroll_left/right/to_left`）执行完即调用
  `sync_viewport_group()`：把焦点窗格的 `scroll_anchor()`（视觉行，非文档行，
  wrap 下依然精确）映到其余**可见且显示同一 Tab** 的窗格，并同步它们的
  `scroll_by_tab` 已保存锚点。
- 同步放在命令 lambda 里而不是 `App::execute` 的后置钩子，因为 Lua/测试直接经
  `commands().execute()` 执行、不经过 `App::execute`；放在钩子里会让这两条路径行为分叉。
- 默认关闭：分屏最常见的用途是同一 Buffer 的双视图对照，各自滚动。

## 7. 每 Buffer 语法窗口缓存

- 绘制前 App 为每个可见窗格以 `(pane_no, tab id)` 为键缓存该窗格字节窗口
  `[first_byte, last_byte)`、行数与文档 revision 对应的 `syntax::Span` 列表——两个窗格
  同 Buffer 不同滚动时不会互相覆盖彼此的条目。
- 命中条件：revision、窗口起止字节、可见行数全等。命中时跳过 `load_syntax` 与
  span 收集，直接把缓存 span 写入该窗格的属性树——同一 Buffer 的第二个窗格、以及
  静止帧（滚动未动、未编辑）都只付一次查询成本。
- 失效点：该 Tab 的文档监听器（revision 变了也会自然 miss，erase 是为了不占内存）、
  `finish_buffer_swap`、`close_document`、关闭窗格/标签、`wire_tab` 重绑。
- 语法引擎本身仍是单一 live parse：绘制时按可见 Buffer park/resume，结束时停回焦点
  Buffer；缓存只消除重复的窗口查询，不改变这个模型。

## 8. 阶段 16 完成状态

规划内功能全部落地：per-view 模型、分屏/焦点/关闭、每窗格标签栏与拖拽、会话 v3、
跨视图光标偏移、流式作业视图亲和、ViewportGroup、每 Buffer 语法缓存。已知未覆盖项
（不属于阶段 16 规划）：块选区与多光标在分屏下的 Lua API 语义仍以焦点窗格为准。

## 9. 泄露审查修复（2026-12-05）

review 抓出的问题已全部修复（ASan 全量 41/41 复验）：

- **主窗格不可关闭**（BLOCKER）：`close_focused_editor_pane` 拒绝槽 0 窗格；
  `teardown_tab` 空出的主窗格自动 refill，而不是悬垂 `editor_view_`。
- **视图槽有界**（MAJOR）：`destroy_view` 墓碑化 + App 槽 free list，槽数 ≤ 窗格上限。
- **关窗格不漏 watcher**（MAJOR）：死亡的 tab 补 `unwatch_key` + `recently_closed_.touch`。
- **卡应答按 tab id 走 owner 窗格**（MAJOR）：`activate_for_save_by_id` /
  `close_blocked_by_id`，焦点移开后答卡不再操作错误窗格的 tab。
- **钩子后重定位窗格**（MAJOR）：close ask / closed 钩子 / 拖拽 arm 之后按 id 重新解析
  pane，钩子内关窗格不再 UAF。
- **restore 去残留**（MAJOR/MINOR）：布局校验先于建 pane（非法树降级为单窗格恢复，tab
  行全部落主窗格）；重复 id 拒绝建 pane；重复行去重；未用 seed 补 close 侧清理。
- **语法缓存按 (pane, buffer) 键**（MINOR）：同 Buffer 双窗格不再互相覆盖条目；
  同窗格重排走 `activate_tab`（语法/LSP/钩子全接线）。
- 测试：parked-anchor shed、窗格关闭丢 watcher、焦点移开后答卡、非法布局降级、
  墓碑槽位（editor）/ tab 命令名（tabs）随行更新。

## 10. 质量批次 A（2026-12-05，ultracode 扫描修复）

三个透镜（泄露 / 设计 / 简化·效率）+ 对抗验证扫出的修复批次（方案见
`.omc/state/stage16-fix-plan.md`，发现清单 `.omc/state/stage16-sweep-findings.md`）：

- **拖空主窗格不再悬空**（BLOCKER）：`move_tab_to_pane` / `split_with_tab` 清空源窗格
  走 `refill_or_close_emptied_pane`（主窗格 refill、其余关闭），不再留下
  `tab()==nullptr` 的主窗格（旧行为：draw 的 focus_span 回退空引用崩溃 + 错 buffer
  编辑）；`span_of` 补空 tab 守卫作纵深防御。
- **激活/停靠/rebind 一揽子**：`rebind_editor_panes(force)` 对已绑定窗格跳过 attach
  （兄弟窗格的行/wrap 缓存与活动滚动锚点不再被每次激活冲掉；`finish_buffer_swap`
  与 restore 强刷）；`open_syntax_for` 对同 tab 活解析直接返回（拖拽重排/分屏落地
  不再整文档重 parse）；`park_active_tab` 的 `Tab::scroll` 改写**焦点窗格**锚点
  （原来写主窗格的——分屏时是另一个 buffer 的滚动位置）；拖拽/第二视图/v2 恢复
  路径补 park。
- **tab 销毁合并**：`destroy_tab_entry` 单一收尾（watcher/reopen、close_document、
  语法缓存、全部窗格的停靠锚点 shed、活解析关闭、注册表 erase），teardown/窗格关闭/
  restore seed 三处拷贝合一，顺带删掉 teardown 的死擦除循环；关闭窗格额外清理已死
  pane_no 的语法缓存行与死亡 tab 的锚点（无界增长类）。
- **窗格构造合并**：`build_editor_pane` + `clone_view_config` 单源（split/restore
  创建的窗格不再漂移），restore 重复 id 拒绝时回退视图槽。
- **渲染期关闭守卫**：draw 期间 `render_phase_` 闩锁，`close_focused_editor_pane` /
  `teardown_tab` 拒绝（tabbar.render / 可见规则 Lua 里 `otter.tab.close` 不再能帧中
  释放窗格）。
- **杂项**：session 布局解析深度上限（恶意文件不再栈溢出）；降级恢复把未建窗格的
  行落回主窗格（光标/选区/滚动不再丢）；D9 卡激活补 save_in_flight 校验；死代码
  （无参 geometry 重载）与过期注释清理。

回归测试：窗格关闭锚点 shed、兄弟窗格滚动保持、焦点窗格锚点镜像、拖空主窗格
refill + 绘制不崩、渲染期关闭拒绝、深嵌套布局降级、降级恢复视图状态。

### 批次 B1（同日，明确缺陷项）

- **共享 tab 关闭保留 LSP/Lua 文档身份**：`destroy_tab_entry` 的 `close_document`
  按 `remove_registry`（最后视图才销毁）门控——被别的窗格共享的 buffer 关闭其中
  一个视图时，hover/goto/诊断与 Lua 文档句柄不再被静默杀死（先于批次 A 的语义缺口）。
- **渲染期守卫扩展**：`otter.session.restore` / 分屏 / 跨窗格移动入口补
  `render_phase_` 拒绝（与 close 两缝同一闩锁）。
- **拖拽源身份**：`Tab_drag` 记录 arm 时窗格 id；release 与落点预览按该 id 解析
  源窗格（拖拽中焦点移动不再把 drop 应用到错误窗格）。
- **拖到边缘分屏的孤儿槽墓碑**：`split_with_tab` 收缩标签列表后，把孤儿 tab 克隆的
  槽位 tombstone（`destroy_view`），槽复用不再复活拖拽期快照光标；`split_with_tab`
  移入公开测试缝（与 move_tab_to_pane 对称）。
- 回归测试：孤儿槽墓碑（tab 级 `selections(1)` 断言）。
- **视图配置旋钮统一**（D8，按建议语义"作用于所有窗格"）：新增
  `App::for_each_pane_view`——`otter.editor.set_wrap/set_caret/set_tab_width/
  set_whitespace/set_padding` 与 `toggle_wrap` 命令走同一入口（此前 Lua 只作用
  主窗体、命令作用所有窗格的语义分叉收口）；新窗格仍从主窗体克隆初始配置。
  回归：Lua 设置三旋钮后分屏窗格跟随（script_test）。

## 11. 验证

- 纯模型：`test_editor` 覆盖槽位独立、克隆、销毁回退、`reset` 全清；`test_display_map`
  覆盖同一文档上的两个 Viewport 独立滚动与 `rebind` 清缓存。
- App 回归：`test_tabs`（park/restore 锚点）、`test_session`（v2 往返）、
  `test_lsp_landing` / `app_test`（`app.viewport()` 断言）、`test_render`。
- 全量：`xmake build -y --all && xmake test -y`。
