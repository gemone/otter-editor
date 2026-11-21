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
  progress      // 可选，0..100（Progress 形态）
}
```

动作**不属于 Message**，而是 Popup 卡片的固定槽位（`Popup_action{label, run}`，见 §3b）：
消息可以只存在于历史/Toast 中，动作则需要一个明确决策，只能由持有键盘的模态卡片提供；
且动作目前只允许 C++ 回调，避免 `sol::function` 跨 Lua reload 存活（§5）。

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

### b) Popup —— 浮动卡片（P2）

- 标题 + 正文（可多行）+ 动作行，顶部居中，风格同 M-x 调色板。
- **模态**：确认框、数据丢失警告——抢焦点，Esc/Enter 关闭；用于替代现有 `confirm_`（y/n 语义保留）。
- **非模态**：错误详情、长信息——不抢焦点，可继续编辑；Esc 关闭，点击关闭。
- **动作卡 ⇒ 模态**：动作需要一个明确决策，非模态卡不拥有键盘，所以带动作的卡片必定模态。
  最多 3 个固定槽位，渲染为 `[1] 标签` … `[3] 标签`；`1..3` 在 `popup` 状态下绑定到
  `popup_action_1..3`（与其它默认键一样可重绑），Enter/`popup_yes` 运行槽位 1，
  Esc/`popup_no` 关闭且不运行任何动作；越界数字是空操作（卡片保留）。
  提示行是 `Enter: <标签1>  Esc dismiss`（无动作的确认卡仍是 `[Y/n] Esc cancels`）。
  第 4 个及之后的动作入队时被丢弃并写日志。
- 动作卡**不抢占**仍在输入的 prompt/M-x/选择器：它排队，等该表面关闭后由既有提升路径接管
  （异步保存失败不能打断半行命令）。
- 动作在卡片出队之后运行且只运行一次；`discard_popups` 与状态 `on_exit` 只走 `no`，
  未作答的卡片永不触发动作。动作回调必须不抛异常（与所有命令处理器同一契约）。
- 同时最多一个 Popup；其余排队，前一个关闭后出现。

### c) Progress —— 粘性进度（P1 接入状态行，P3 收敛）

- 进度**不进消息队列**（§1）：Saving / Cutting / Redoing|Undoing / Pasting
  四个徽标固定在状态行左侧，由 `app/progress.h` 的纯采样器
  `progress_badges` 统一给出文本与顺序。绘制、Lua 状态行槽位的宽度预留与
  测试共用这一个来源，字符串与顺序不会漂移。
- 完成的正面信号是一个 Toast（而非无声消失）：保存成功 `Saved`；若同一次
  完成已经发出撤销历史警告，则只保留那条警告。渐进粘贴在第一个可见帧捕获
  待插入总量，≥ 1 MiB 时在排空后发 `Pasted <N> MiB`；小粘贴不发。
- 延后：Progress-as-Message（把进度放进消息队列）、cut / replay 的完成 Toast。

## 4. 行为细节

- **停顿（dwell）**：消息满时长显示后才关闭；最后 300 ms 淡出（按帧插值背景透明度）。
- **暂停计时**：`prompt_` 打开（命令行输入）、粘贴或流式替换进行中 → 倒计时冻结，
  结束后继续。错误（粘性）不受影响。
- **Esc**：命令行的其它层优先（先关 prompt、清选区），最后才关闭 Toast——
  即 Esc 的现有「由内向外」顺序里新增最外一层。
- **点击** Toast → 打开详情 Popup（P2）；无详情时仅关闭。命令行或 M-x/选择器
  正在输入时点击不打开卡片（否则会盖住正在输入的表面），Toast 保留。
- **历史**：环形缓冲 100 条；`M-x messages` 打开非模态弹层，显示最新 20 条
  （标题 `Messages (N)`，截断时 `Messages (20 of N)`），每行
  `级别标记 + 文本 ×N + [source]`；空历史显示 `No messages`。Lua 可读。

## 5. Lua API（P1 起）

```lua
otter.message.post(severity, text, opts?)   -- 返回 id；opts: detail, source, duration_ms
otter.message.dismiss(id)
otter.message.current()                     -- 当前可见消息或 nil
otter.message.history(n)                    -- 新→旧，{id, severity, text, detail, source, count, at}
```

校验：severity 必须是四个字符串之一；duration 0..30000；非法值返回 false 并写 warning（与 `otter.search.*` 一致）。

动作回调**暂无 Lua 入口**：`sol::function` 放进卡片队列会跨 reload/rollback 存活（回滚只清扫注册表），
需要带 generation 标记的动作注册表之后再开放；当前动作只由 C++ 调用点提供。

## 6. 主题键

- `message.info` / `message.success` / `message.warn` / `message.error`
  （文字与图标色；P3 起生效：Toast 与 Popup 标题共用）
- `message.popup.bg` / `message.popup.border`（模态卡片底色与边框）
- `message.progress`（状态行进度徽标色；P3 起生效）

默认：info 灰、success 绿、warn 琥珀（沿用现 `kNoticeFg`）、error 红。
五个 message.* 键都已写进 `themes/dark.json`，取值就是今天的像素；缺省的键
回退到编译期常量（`ui::resolve_color` 契约），所以旧主题观感不变。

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
- 动作卡：模态归属 `popup` 状态、`1/2/3` 各只运行一次、Esc 不运行、Enter/y 运行槽位 1、
  越界槽位空操作、第 4 个动作被截断、排队提升、M-x 活跃时延后而不是顶替、
  行/提示字节固定、保存失败的重试（只在 `start_save` 接受时才关掉该错误消息）。
- Progress（P3）：`progress_badges` 纯函数——空读数、各任务单独、save+cut+paste
  的顺序、Redoing/Undoing 措辞、1 MiB 边界（含与不含 `N MiB queued`）；保存完成
  发 `Saved`，小粘贴（观测不到渐进任务）不发 Toast。
- 主题（P3）：`themes/dark.json` 携带五个 message.* 键；`resolve_color` 覆盖命中
  与缺省回退。

## 9. 分期

- **P1**：`Notifications` 核心 + Toast 渲染 + 暂停 + Esc + 去重/限流 + 历史缓冲 + Lua post/dismiss/history + 迁移 `show_status_notice` 与关键错误点 + 测试。
- **P2**：Popup —— 模态卡片与非模态详情卡已实现（队列、Esc 提升、主题键、
  Toast 点击打开详情、Esc/点击关闭；提升会等待仍在输入的 prompt/M-x/选择器，
  非模态卡在这些表面之前让位而不是覆盖）、`M-x messages` 历史弹层；
  **动作键已实现**（模态卡片固定槽 1..3、仅 C++ 回调；首个调用点是异步保存失败的重试）。
  延后：Lua 动作回调、选择行导航、>3 个动作、动态键、Toast 上的动作、Progress 动作。
- **P3**：Progress 收敛——`progress_badges` 采样器（状态行的文本与顺序单点化，
  徽标文本字节不变）+ 完成 Toast（`Saved`、`Pasted <N> MiB`）+ 五个 message.*
  主题键（`themes/dark.json`，缺省回退到编译期常量）。
  延后：Progress-as-Message（进度进队列）、cut / replay 的完成 Toast、Toast 上的动作。
