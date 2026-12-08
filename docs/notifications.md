# 消息机制（Toast / Popup / Progress）

本文是消息系统的规格：一条消息只有一处数据源，三种呈现形态，行为不随调用点漂移。
裁决（2026-11-21）：Toast 单槽 + 队列计数；error 粘性手动关闭；Popup 分模态/非模态按用途；
Toast 计时在用户输入或重活（粘贴/替换）期间暂停。

## 1. 与状态行的分工

状态行（status lane）有两类内容，**不混用**：

- **状态**：随帧刷新的实时文本（`Searching... N hits`、`Saving... N%`、模式/行列）。
  仍由现有字段直接绘制，不进队列。
- **消息**：一次性事件（成功/警告/错误），进 `Notifications`，有超时、级别、历史。

消息存在时**覆盖**状态行的状态文本；消息消失后状态文本立即回到原样。

裁决：**Progress-as-Message 永久关闭**。实时进度只属于状态行（§3c），不进入消息队列，
也不参与去重、优先级或历史。

## 2. 数据模型

```
Message {
  id            // 单调递增
  severity      // info | success | warn | error
  text          // 单行摘要
  detail        // 可选，多行（错误详情、路径列表）
  source        // 可选，模块名（"lua"、"file"、"lsp"…）
  duration_ms   // 0 = 粘性；否则默认值见下
  remaining_ms  // 倒计时（暂停时不减）
  count         // 去重计数（×N）
}
```

两条写入路径：

- `post`：可见 Toast。去重、限流、优先级见下。
- `record`：**仅历史**。同样的 `Message` 形状，但不占可见槽、不进限流、不去重；
  `M-x messages` 与 `otter.message.history` 可见，`otter.message.current()` 永不返回它。
  `dismiss(id)` 对仅历史的消息返回 false（历史是一条日志）。

动作**不属于 Message**，而是 Popup 卡片的固定槽位（`Popup_action{label, key?, run, lua_ref}`，
见 §3b）：消息可以只存在于历史/Toast 中，动作则需要一个明确决策，只能由持有键盘的
模态卡片提供。动作来源有二：C++ lambda（如保存失败的重试），或经过 generation 标记的
Lua 回调 ref（§5）。

### 默认时长

| 级别 | 默认 | 行为 |
|---|---|---|
| success | 3000 ms | 自动关闭 |
| info | 3000 ms | 自动关闭 |
| warn | 6000 ms | 自动关闭 |
| error | 粘性 | 需 Esc 或点击关闭 |

调用点可覆盖（`duration_ms`），全局夹取 300 ms – 30 s；`duration_ms=0` 表示粘性。

### 去重与限流

- 同 `severity+text+source` 且仍可见/在队 → 不新增，`count++` 并**重置倒计时**；显示 `text ×3`。
- 每秒最多 5 条进入可见槽；超出合并为一条 `另有 N 条消息`（info，3 s），历史仍逐条记录。

### 优先级

可见槽的占用：`error > warn > info(success)`。更高优先级的消息抢占当前槽，
被抢占的消息**回队**（保留剩余时长），而不是丢弃。

## 3. 呈现形态

### a) Toast —— 状态行内联（默认）

- 单行，按级别着色 + 图标前缀：`✓` success、`ⓘ` info、`⚠` warn、`✕` error。
- 超宽省略号；无边框、不遮挡内容（状态行本来就在底部）。
- 不抢焦点、不影响键盘。

### b) Popup —— 浮动卡片（P2；P5 扩充动作卡）

- 标题 + 正文（可多行）+ 动作行，风格同 M-x 调色板。
- 正文**存储仍是纯文本**（历史/测试按原字节比较）；绘制端按 Markdown 解释——标题、
  粗斜体、`代码`、列表、引用、链接会以 `markup.*` 样式渲染，普通日志行保持原样。
- **位置**：消息卡（历史/详情/动作）默认**右上角**；确认卡（删除等）固定居中，不随配置移动。
  `otter.message.configure({popup_position="..."})` 改为九宫格任意锚点（`top-left` … `bottom-right`），
  只作用于消息卡。卡片在内容带内定位：左右 40px、上方 12px 边距，底部卡离状态栏 4px
  （窗口过小时按最小边距落位，内容可能超出）。
- **模态**：确认框、数据丢失警告——抢焦点，Esc/Enter 关闭；用于替代现有 `confirm_`（y/n 语义保留）。
- **非模态**：错误详情、长信息——不抢焦点，可继续编辑；Esc 关闭，点击关闭。
- **焦点与键位**：非模态卡是一个**焦点层**，拥有自己的最小键位层（Esc / Ctrl-g 关闭卡片）；
  未绑定的键继续落到编辑器与 mode（vim 的 `j`/`k`、插入文本都不受影响）。该层在面板与
  mode 键之前、`on_key_press` 之后；正输入一半的键序列（pending）仍由序列层优先，
  C-g 不会在序列中途被卡片吞掉。模态卡的键盘由 `popup` redirect 状态独占，不会与编辑器
  mode 共享。
- **动作卡 ⇒ 模态**：动作需要一个明确决策，非模态卡不拥有键盘，所以带动作的卡片必定模态。
  最多 **9 个槽位**（`kPopupActionSlots`），固定 **3 行窗口**（`kPopupActionVisible`）；
  第 10 个及之后的动作入队时被丢弃并写日志。
- **渲染**：
  - 无 `key` 的行是 `[n] 标签`，`n` 是**绝对槽位**（不是高亮位置），所以数字键始终
    对应屏幕上印出的编号；声明了 `key` 的行是 `[k] 标签`（`[k]` 是该行自己的快捷键）。
  - 窗口之外还有动作时，在首/尾插入指示行 `↑ more` / `↓ more`；滚动位置由共享的
    列表规则决定，高亮行永远落在窗口内。
  - 高亮行用 `kCurrentLineBg` 背景，其余动作行用 `kStatusFg`；指示行用 `kLineNoFg`。
  - 提示行：只有一个动作时 `Enter: <标签>  Esc dismiss`；两个及以上时
    `Enter: <标签>  ↑↓ select  Esc dismiss`（`<标签>` 是高亮行）。
- **选择与执行**：
  - `↑`/`↓`（以及 `Ctrl-p`/`Ctrl-n`，命令 `popup_action_prev`/`popup_action_next`）
    移动高亮并在 3 行窗口内滚动；首尾**环绕**，所以方向键永远不会卡死。
    动作不超过 1 个时为空操作。
  - `Enter` / `popup_yes` / `y` 运行**高亮行**（不是固定槽位 1）；`y`/`Y` 是 Enter 的别名。
  - 数字 `1`..`9` 直接运行**绝对槽位**；越界数字是空操作（卡片保留）。
  - `Esc` / `popup_no` / `n` / `N` 关闭且不运行任何动作。
  - 动作在卡片出队之后运行且只运行一次；`discard_popups` 与状态 `on_exit` 只走 `no`，
    未作答的卡片永不触发动作。动作回调必须不抛异常（与所有命令处理器同一契约）。
  - 数字与方向键都是 `popup` 状态下的默认绑定，与其它默认键一样可由用户重绑
    （`popup_action_1..9`、`popup_action_prev/next`）。
- **动态键（每行一个单字符）**：
  - 允许：小写字母，以及可打印的非数字标点（SDL 会把 Shift+标点折叠成该字符，例如 `:`）。
  - 拒绝：数字 `1..9`（与绝对槽位冲突）、`y`/`n`（与 yes/no 冲突）、大写字母
    （Shift+字母只能以一个带 shift 的键码到达，无修饰分派永远匹配不到）、
    非 `0x21..0x7E` 的字节、同一张卡内重复的 key。
  - 分派优先级：`on_key_press` 钩子**最先**（Lua 返回 false 可以吞掉一切，包括已声明的
    动作键——刻意为之，Lua 有最后发言权）；然后是活动动作卡的动态键；最后才是用户
    键位与数字槽位。声明过的动作键即使被用户重绑到同一字符，也优先执行该行。
  - 只有真正持有键盘的 `popup` 状态响应动态键。被延后的卡片不响应，字符落到正在输入的
    M-x/prompt/选择器（不会丢字，也不会误触动作）。
- **延后（defer_while_redirect）**：动作卡**不抢占**仍在输入的 prompt/M-x/选择器：
  它排队，等该表面关闭后由既有提升路径接管（异步保存失败不能打断半行命令）。
- **过期卡片（stale）**：卡片持有的是 Lua 注册表中的 ref，而不是 `sol::function`。脚本
  reload 或 per-file rollback 之后 ref 可能失效：
  - 每次 `restore_snapshot` 结束时主动清扫（`prune_script_actions`），按原因各发一条
    去重后的 warn：`Action unavailable — script reloaded` 与
    `Action unavailable — script removed it`（`source = "lua"`），并写一条日志；
  - 按键时仍再校验一次存活（防御竞态）：ref 失效则关闭卡片、不运行回调。
- 同时最多一个 Popup；其余排队，前一个关闭后出现。

### c) Progress —— 粘性进度（P1 接入状态行，P3/P6 收敛）

- 进度**不进消息队列**（§1）：Saving / Cutting / Redoing|Undoing / Pasting
  四个徽标固定在状态行左侧，由 `app/progress.h` 的纯采样器
  `progress_badges` 统一给出文本与顺序。绘制、Lua 状态行槽位的宽度预留与
  测试共用这一个来源，字符串与顺序不会漂移。
- 完成的正面信号是一个 Toast（而非无声消失），级别统一 `success`、默认 3 s
  （与 `Saved` 相同），不新增主题键：
  - **保存**：成功 `Saved`；若同一次完成已经发出撤销历史警告，则只保留那条警告。
  - **渐进粘贴**：第一个可见帧捕获**待插入总量**（不是首片之后的剩余量），
    总量 ≥ 1 MiB 时在排空后发 `Pasted <N> MiB`；小粘贴不发。
  - **cut**：后台流式作业完成时，若总量 ≥ 1 MiB（`kCut_toast_min`）且该作业确实是
    删除（流式 yank 只填寄存器、粘贴替换捕获只服务粘贴，两者都不发）→ `Cut <N MiB>`。
  - **replay**：撤销/重做链保持可见 ≥ 500 ms（`kReplay_toast_min`）且字节数 > 0 →
    `Redid <大小>` / `Undid <大小>`（`<大小>` 在 1 MiB 以下用 KiB，否则用 MiB）；
    低于 500 ms，或只是元数据链（0 字节，读出来
    会是 `0 KiB`）时保持静默。
- Progress-as-Message 已裁决永久关闭（§1）。

## 4. 行为细节

- **停顿（dwell）**：消息满时长显示后才关闭；最后 300 ms 淡出（按帧插值背景透明度）。
- **暂停计时**：`prompt_` 打开（命令行输入）、粘贴或流式替换进行中 → 倒计时冻结，
  结束后继续。错误（粘性）不受影响。
- **Esc**：有非模态卡时，卡片自己的焦点层先接 Esc/C-g（关闭卡片）；否则命令行的其它层
  优先（先关 prompt、清选区），最后才关闭 Toast——即 Esc 的现有「由内向外」顺序里新增
  最外一层。
- **点击** Toast → 打开详情 Popup（P2）；无详情时仅关闭。命令行或 M-x/选择器
  正在输入时点击不打开卡片（否则会盖住正在输入的表面），Toast 保留。
- **历史**：环形缓冲 100 条；`M-x messages` 打开非模态弹层，显示最新 20 条
  （标题 `Messages (N)`，截断时 `Messages (20 of N)`），每行
  `级别标记 + 文本 ×N + [source]`；空历史显示 `No messages`。Lua 可读。

## 5. Lua API（P1 起；P4 起支持动作）

```lua
otter.message.post(severity, text, opts?)   -- 返回 id
-- opts: detail:string, source:string, duration_ms:integer,
--       actions:{{label:string, run:function, key?:string}, ...}|nil
otter.message.dismiss(id)
otter.message.current()                     -- 当前可见消息，或 nil
otter.message.history(n)                    -- 新→旧，{id, severity, text, detail, source, count, at}
otter.message.configure{popup_position="..."} -- 九宫格锚点，返回 boolean
```

`configure` 校验：`popup_position` 必须是九个字符串之一
（`top-left`/`top-center`/`top-right`/`center-left`/`center`/`center-right`/
`bottom-left`/`bottom-center`/`bottom-right`），默认 `top-right`；只移动消息卡，
确认卡保持居中。未知名称或非字符串返回 false 并写 warning，保留上一个有效锚点。
该值参与脚本 rollback 快照。

校验：severity 必须是四个字符串之一；duration 0..30000；非法值返回 false 并写 warning（与 `otter.search.*` 一致）。

`actions` 的形状与校验（整张表**先全部校验，再注册**；被拒绝的 post 不留下注册行、
不写历史）：

| 输入 | warning 文本 |
|---|---|
| `actions` 不是 table | `actions must be a table` |
| 条目数为 0 或 > 9 | `actions must hold 1..9 entries` |
| 条目不是 table | `each action must be a table {label, run, key?}` |
| `label` 缺失/空 | `action label must be a non-empty string` |
| `run` 不是函数 | `action run must be a function` |
| `key` 非字符串或长度 ≠ 1 字节 | `action key must be a one-character string` |
| `key` 在 `0x21..0x7E` 之外，或是数字 `1..9` | `action key must be a printable non-digit character` |
| `key` 是大写字母 | `action key must be lowercase (Shift+letter cannot reach the card)` |
| `key` 是 `y`/`n` | `action key 'y' conflicts with popup_yes (use the row instead)` |
| 同一张卡内 key 重复 | `action keys must be unique` |

语义：

- 带 `actions` 的 post：消息通过 `Notifications::record` **只进历史**（`M-x messages`
  与 `otter.message.history` 可见，`current()` 看不到），并打开一张模态动作卡；
  返回历史 id。
- 不带 `actions` 的 post：走可见 Toast，返回可见 id（被限流时为 0）。
- **generation 标记的注册表**：`run` 存为 `sol::protected_function`，由 script 层
  `ActionRegistry` 持有；每行拿到 `(generation << 32) | id` 的纯数字 ref，App 的卡片
  只存 ref，从不存 sol handle。
  - `ScriptEngine::reload()` 先递增 generation 再清空注册表：旧 ref 一律读作
    stale_generation，不可能碰到已销毁的 Lua state。
  - per-file rollback 恢复快照：较早文件的行原样保留（同一 generation、同一 id 与
    sol state），随后 `prune_script_actions` 关闭失效卡片（§3b）。
  - 运行期 Lua 错误只写一条限速 warning，不抛异常（与命令处理器同一契约）。

`otter.message.current()` 仍只回答可见 Toast；仅历史消息（含动作卡）不出现在这里。
`dismiss(id)` 对仅历史消息返回 false（历史是日志）。

## 6. 主题键

- `message.info` / `message.success` / `message.warn` / `message.error`
  （文字与图标色；P3 起生效：Toast 与 Popup 标题共用）
- `overlay.background` / `overlay.border`（卡片与所有重定向面的底色与边框，
  见 overlay.* 共享词汇表）
- `message.progress`（状态行进度徽标色；P3 起生效）

默认：info 灰、success 绿、warn 琥珀（沿用现 `kNoticeFg`）、error 红。
五个 message.* 键都已写进 `themes/dark.json`，取值就是今天的像素；缺省的键
回退到编译期常量（`ui::resolve_color` 契约），所以旧主题观感不变。
动作行复用 `kStatusFg` / `kCurrentLineBg`，没有单独的主题键。

## 7. 迁移

- `show_status_notice(text)` → `post(info, text, 3000)`；调用点语义不变，但开始自动消失。
- 直接写 `status_notice_` 的**实时状态**保持不变；一次性**事件**改走 `post`，
  并显式给出级别（保存失败 = error 粘性、剪贴板超限 = warn、撤销历史不可用 = warn）。
- `confirm_` 在 P2 并入 Modal Popup（y/n 行为与回调不变）。
- 状态名 `confirm` 改为 `popup`；命令 `confirm_yes` / `confirm_no` / `confirm_accept`
  改为 `popup_yes` / `popup_no` / `popup_accept`。用户配置中的旧绑定会在加载时因
  `unknown state 'confirm'` 报错，需要同步改名。

## 8. 测试

- 可注入时钟：`Notifications::tick(now, paused)` 由调用方推进，测试确定性。
- 覆盖：默认时长、粘性错误、暂停/恢复、去重计数与计时重置、优先级抢占与回队、
  限流合并、历史环形缓冲、Lua 参数校验、Esc 关闭顺序。
- `M-x messages` 卡片：行序（新→旧）、级别标记、×N、`[source]`、20 条上限与标题、
  空历史、非模态不抢键盘（打字仍进文档）、Esc 关闭。
- 焦点与位置（P7）：非模态卡自己的键位层关闭卡片（Esc/C-g），未绑定键仍到 mode；
  九宫格锚点的几何字节、名称往返、未知名称回退；消息卡默认右上/确认卡居中；
  `otter.message.configure` 校验与 rollback 恢复；`otter.editor.configure` 的
  padding 生效与校验。
- 动作卡（P4/P5）：
  - 模态归属 `popup` 状态；`1..9` 每个槽位各只运行一次；越界数字空操作；
    第 10 个动作被截断；Esc/`n` 不运行；`Enter`/`y` 运行**高亮行**。
  - 3 行窗口与 `↑ more`/`↓ more` 指示的字节；高亮导航首尾环绕；≤1 个动作时导航空操作；
    队列提升；M-x 活跃时延后而不是顶替；两种提示行字节。
  - 动态键：运行自己的行、压过同字符的键位、被延后的卡片不响应（字符进入 M-x 文本）。
  - 过期卡片：reload 与 rollback 各清扫一次并只发对应的 warn；失败配置的卡片被
    rollback 清掉，较早文件的卡片存活。
  - Lua 侧：`opts.actions` 校验矩阵；generation 标记、reload 后 stale、按行恰好运行一次。
  - 保存失败的重试（只在 `start_save` 接受时才关掉该错误消息）。
- Progress（P3/P6）：`progress_badges` 纯函数——空读数、各任务单独、save+cut+paste
  的顺序、Redoing/Undoing 措辞、1 MiB 边界（含与不含 `N MiB queued`）；保存完成
  发 `Saved`；小粘贴（观测不到渐进任务）不发 Toast；`format_size` 字节
  （`0 KiB` / `1023 → 1 KiB` / `1 MiB` / `8 MiB`）；cut/replay 完成 Toast；
  8 MiB 渐进粘贴经 `App::pump_idle()` 在有界迭代内排空，只发一条
  `Pasted 8 MiB`（无事件洪泛、无线程、无 quit 管道）。
- 主题（P3）：`themes/dark.json` 携带五个 message.* 键；`resolve_color` 覆盖命中
  与缺省回退。

## 9. 分期

- **P1**：`Notifications` 核心 + Toast 渲染 + 暂停 + Esc + 去重/限流 + 历史缓冲 + Lua post/dismiss/history + 迁移 `show_status_notice` 与关键错误点 + 测试。
- **P2**：Popup —— 模态卡片与非模态详情卡已实现（队列、Esc 提升、主题键、
  Toast 点击打开详情、Esc/点击关闭；提升会等待仍在输入的 prompt/M-x/选择器，
  非模态卡在这些表面之前让位而不是覆盖）、`M-x messages` 历史弹层；
  **动作键已实现**（模态卡片、仅 C++ 回调；首个调用点是异步保存失败的重试）。
- **P3**：Progress 收敛——`progress_badges` 采样器（状态行的文本与顺序单点化，
  徽标文本字节不变）+ 完成 Toast（`Saved`、`Pasted <N> MiB`）+ 五个 message.*
  主题键（`themes/dark.json`，缺省回退到编译期常量）。
- **P4**：Lua 动作——generation 标记的 `ActionRegistry`（App 只存 ref；reload 递增
  generation 并清空，rollback 参与快照）、`otter.message.post opts.actions` 的整表校验、
  仅历史的 `Notifications::record` 与模态动作卡、reload/rollback 的卡片清扫。
- **P5**：动作卡扩容——9 个槽位、固定 3 行窗口与 `↑ more`/`↓ more`、`↑`/`↓`/`C-p`/`C-n`
  高亮导航、`Enter`/`y` 运行高亮行、数字 `1..9` 绝对槽位、每行动态键（校验与分派优先级）、
  两种提示行。
- **P6**：完成 Toast——cut（≥ 1 MiB）与 replay（≥ 500 ms 且字节 > 0）的 `Cut` /
  `Redid|Undid` 行、`format_size`、渐进粘贴 Toast 改报总插入量、`App::pump_idle()`
  测试缝与 8 MiB 粘贴 e2e。
- **P7**：卡片焦点与位置——非模态卡拥有独立的最小键位层（Esc/C-g 关闭，其余键回落给
  编辑器/mode，不再依赖 base `cancel` 是否被 mode 的 Esc 挡住）；九宫格
  `popup_position` 与 `otter.message.configure`，所有 popup 卡片共用，参与 rollback。
  延后：Toast 上的动作（由 §1 的裁决在构造上就不可能）、Progress 动作、
  每个动作单独的主题键。
