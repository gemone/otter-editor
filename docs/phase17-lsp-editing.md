# 阶段 17：LSP 编辑能力与宏录制/回放

> 落地记录（2026-12-02）。参考稿把 WorkspaceEdit 引擎、重命名、格式化、代码操作、
> 签名帮助和宏都列为新做；实现时核实到**重命名与 WorkspaceEdit 应用早已落地**
> （gR 确认带 + 分组 undo，`apply_workspace_edits`），因此本阶段只补真正缺失的
> 格式化、代码操作、签名帮助与宏，并把已有引擎的「同文本替换」扩展成「逐条文本替换」。

## 1. 范围

做：

- `textDocument/formatting`（整篇）与 `textDocument/rangeFormatting`（主选区）。
- `textDocument/codeAction`：带选区/光标与重叠诊断；可滚动面板；WorkspaceEdit 应用；
  `workspace/executeCommand`。
- `textDocument/signatureHelp`：triggerCharacters 自动触发 + 手动命令；持续提示框。
- 宏：录制原始 key/text、命名存储、每帧有界回放；`q` / `@`；`otter.macro.*`。
- Lua：`otter.lsp.rename/format/code_action/signature_help`。

不做（沿用参考稿的取舍）：跨文件 undo 组、保存时自动格式化（Lua
`format.before_save` 槽已能组合）、语义高亮、内联补全、调用层次。

## 2. 协议层（`src/lsp`）

`ServerCapabilities` 新增 `formatting`、`formatting_range`、`code_action`、
`signature_help` 与 `signature_triggers`。initialize 时客户端声明
formatting / rangeFormatting / codeAction（`codeActionLiteralSupport`，让服务器返回
带 WorkspaceEdit 的 CodeAction 而非裸 Command）/ signatureHelp（plaintext）。

同时补齐 `references` / `rename` 的能力声明（两者早已实现，此前只是没有 advertise）。
`features.{h,cpp}` 新增（返回类型均不持有 nlohmann，供 `Tab::Lsp_latch`/面板使用）：

- `parse_text_edits(result)` — 裸 `TextEdit[]`（格式化）。
- `parse_code_actions(result)` — 同时接受 CodeAction 与裸 Command；`disabled` 跳过；
  `arguments` 序列化成 JSON 文本；没有任何 edit/command 的行丢弃。
- `signature_help_text(result)` — 活动签名的 label + 参数列表，活动参数用 `[ ]` 标出；
  参数 label 支持字符串与 `[start,end]` 偏移两种 LSP 形状。

## 3. 格式化

命令 `lsp_format`（base `ctrl-shift-i`）。有主选区且服务器支持 rangeFormatting 时发
`textDocument/rangeFormatting`，否则整篇 `formatting`；options 取
`editor_panel().tab_width()` + `insertSpaces:true`。响应作为一条 `File_edits` 进
`Kind::format` latch，落地时逐条转成 `editor::Text_replacement`，由
`Editor::apply_replacements(..., "lsp-format")` **一次 undo 组**应用。空响应提示
"Already formatted"；越界/重叠整批拒绝时提示失败。

## 4. 代码操作

命令 `lsp_code_action`（base `ctrl-.`）。范围 = 主选区或光标；`context.diagnostics`
由 `DiagnosticStore::query(uri, start, end)` 的重叠诊断转换而来。响应进
`Kind::code_action` latch，落地打开 `Code_action_panel`：

- Up/Down（Ctrl-p/n）移动，Enter 确认，Esc 关闭，其它键关闭并继续走原分发。
- 面板显示 title + kind，最多 8 行，自动滚动；打开期间的 IME 文本提交先关面板。
- 确认时先比对请求时 revision，漂移则提示 stale；随后
  `apply_workspace_edits(action.edit, /*old_name=*/{})`，再向同一客户端发
  `workspace/executeCommand`（`arguments` 反序列化，响应忽略）。
- `apply_workspace_edits` 的已打开 tab 分支从 `replace_ranges`（全同文本）改为
  `apply_replacements`（逐条文本），rename 的「当前文本必须等于旧名」校验保持不变；
  tag 分别是 `"rename"` / `"lsp-edit"`。

## 5. 签名帮助

命令 `lsp_signature_help`（手动）；insert 态每次文本落地后，若文本包含服务器的任一
triggerCharacter 则自动请求。响应进 `Kind::signature` latch，落地设置
`Signature_panel`（与 hover 共用绘制盒子，贴着光标下缘）。面板**持续到 Esc 或空响应**，
打字不关闭；request-time caret 随 latch 保存，后台 tab 切回时 caret 变了就丢弃
（与 completion 同一条判旧规则）。

## 6. 宏

`src/app/macro.{h,cpp}` 的 `Macro_book` 只存事件与命名，不依赖 App：

- 录制点**在 `handle_event` 的原始事件边界**：key_down 与 text_input 各记一条。
  回放和 paste_queue 内部重放直接调用 `dispatch_key`/`handle_text_input`，因此不会被
  二次录制；当时被吞掉的 text 也会被记录，回放时同一状态会同样吞掉。
- `q`（normal）切换录制；停止时会丢掉结尾那个未修饰的 `q` 停止键。`@` 回放最近
  录制/回放的宏；`macro_repeat_last` 供 M-x/Lua 重复。
- 回放每 tick 至多 10 条，在两个位置推进：主循环事件排水期内（用户输入不会饿死宏）
  和 `idle_services`（安静时继续）。回放直接走正常 key/text 分发，所以宏是
  「输入事件重放」，对模式/状态敏感——与 Vim 寄存器宏语义一致。
- 录制时状态栏显示 `REC`。Esc 在回放中先终止回放，再照常分发该键。

## 7. 命令、键位与 Lua

| 命令 | 默认键 | 作用 |
|---|---|---|
| `lsp_format` | `ctrl-shift-i` | 格式化整篇/选区 |
| `lsp_code_action` | `ctrl-.` | 代码操作面板 |
| `lsp_signature_help` | —（自动触发为主） | 手动请求签名 |
| `macro_toggle_recording` | `q`（normal） | 开始/停止录制 |
| `macro_play_last` | `@`（normal） | 回放最近宏 |
| `macro_repeat_last` | — | 再次回放 |

Lua：

```lua
otter.lsp.rename(new_name)      -- 打开现有 gR 确认带
otter.lsp.format()
otter.lsp.code_action()
otter.lsp.signature_help()

otter.macro.start_recording(name)
otter.macro.stop_recording()
otter.macro.play(name, repeat)  -- 返回 boolean
otter.macro.list()
otter.macro.clear()
otter.macro.is_recording()
```

全部进入 runtime manifest；`otter.lua` 类型声明与 manifest 的 parity 测试覆盖签名。

## 8. 验证

- `tests/lsp_test.cpp`：capability 解析、初始化帧声明、TextEdit/CodeAction/
  SignatureHelp 解析（含 `[start,end]` 参数 label）。
- `tests/lsp_landing_test.cpp`：format 落地 + 一次 undo、code-action 面板、
  signature 面板开关。
- `tests/app_test.cpp`：`Macro_book` 单元（停止键丢弃、命名、清空）与 modal 插件下的
  `q → 输入 → q → @` 端到端回放。
- `tests/script_test.cpp`：manifest 与 `otter.lua` 的签名 parity。
- 三平台 `xmake test -y`；手测 clangd/lua-language-server 的格式化、Ctrl+.、`(` 触发。

## 9. 后续补丁：面板 Markdown 与溢出（2026-12-02）

**Markdown 渲染（`src/render/markdown.{h,cpp}`）**：LSP hover/诊断文本落地时解析一次，
按行存 `Markdown_line`（run = 文本 + 主题样式名 + bold/italic/underline）。支持
ATX 标题、围栏代码块、引用、列表、分隔线、`` `code` ``、`**bold**`、`*italic*`、
`~~strike~~`、`[text](url)` 与反斜杠转义；snake_case 的 `_` 不当作斜体。绘制时按
`markup.*` 主题名取色，粗/斜体/粗斜体使用 TextRenderer 的三套独立字体句柄（
`TTF_SetFontStyle`；`Backend::draw_text_styled`/`measure_text_styled`，默认实现退化为
普通绘制，测试 fake 不受影响），`~~strike~~` 画删除线，链接画下划线。反斜杠只在
Markdown 标点前当转义，HTML 只剥离白名单标签（`<br>` 等），普通日志文本不被改写。
hover/诊断和**消息卡**都走这条路径；补全文档仍未展示（后续可复用同一路径）。

**面板溢出**：

- 所有 App 绘制的单行面（hover/signature 卡片、补全、代码操作、M-x、which-key、
  状态栏各段、fuzzy/browser 结果、引用带/peek）先按可用宽度 `fit_status_text`/
  `text_fit::ellipsize` 截断，再以 `Backend::set_clip` 为兜底；引用 peek/带、终端
  与编辑器正文整块加 clip，换行关闭的长行不再画进相邻面板。
- 终端整块裁剪，宽字形（emoji/CJK 末列）不会溢出；文件树长名补 `…`；
  标签栏在标签多于可视宽度时把窗口滑动到**当前活动标签**，左侧以 `…` 标记隐藏前缀
  （键盘切换后目标始终可见、可点击）。
- `draw_edit_line`（prompt/M-x/fuzzy/browser 查询）支持水平滚动：长查询把左侧折叠成
  `...`，光标与 IME 锚点始终留在窗口内。
- 输出面板按行首级别标签着色（`[ERROR]`/`[WARNING]`/`[INFO]`/`[DEBUG]`，以及
  `error:`/`warning:`），普通行保持原色。
