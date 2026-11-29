# 阶段 15：终端面板

> 落地记录（2026-11-29）。原设计稿以 libghostty-vt + zig 为前提；实现时改为
> Rio 的 `librio`（MIT，xmake 源码包 + cargo），并把 Pty / 键盘编码 / 渲染
> 状态全部收进依赖内部。设计稿中与现有 Panel/Widget 架构不符的部分已重写。

## 1. 范围

做：
- 内置第五种面板 `terminal`（隐藏启动、按需拉起 shell）。
- 终端核心：`librio`（PTY + VT 解析 + render-state pull API + 键盘编码）。
- 渲染：cell/颜色/粗体/下划线/删除线/反显/光标（块/竖线/下划线）+ 选区高亮。
- 输入：KeyEncoder 按终端当前模式编码（application cursor、kitty、modifyOtherKeys），
  普通可打印键等待平台 text event（IME/死键/键盘布局）。
- 回看：滚轮 / Shift-PageUp/PageDown 走 scrollback；备用屏上由 librio 转成
  光标键或鼠标报告。
- 选区与剪贴板：拖拽按字符、双击选词、三击选行；`ctrl-shift-c` 复制、
  `ctrl-shift-v` 粘贴（bracketed paste 由 librio 处理）。
- 进程退出提示 + `Enter` 重启；`otter.terminal.*` 与默认键位。

不做（阶段 16）：终端内搜索、程序鼠标上报、主题/字体自定义、多终端、超链接。

## 2. 依赖：librio 作为 xmake 包

- `xmake/packages/librio.lua`：`package("librio")` 钉 **v0.5.32** + tarball
  SHA-256；`on_install` 调 `cargo build -p librio --release --locked
  --no-default-features --features pty`（去掉图片解码），装 `liblibrio.a` /
  `librio.lib` 与 `librio.h` 到 xmake 包目录；`on_load` 只给相对
  `include`/`lib`（绝对路径会被 xmake 再拼一次 installdir，实测会双前缀）。
- `xmake/packages.lua`：`add_requires("librio 0.5.32")`；`terminal` 目标
  `add_packages("librio", "libsdl3", "libsdl3_ttf")`。
- 构建机前置：`cargo`/`rustup` 在 PATH（tag 自带 `rust-toolchain.toml`，
  rustup 首次自动装钉住的 1.99.1）。**不需要 zig**；仓库零第三方源码/
  零预编译二进制。
- Linux 链接需要 `pthread dl m`；Windows `ws2_32 userenv ntdll dbghelp
  advapi32 bcrypt`（Rust staticlib 的系统依赖由包声明）。

## 3. 代码结构

```text
src/terminal/
├── rio.h / rio.cpp          librio C ABI 的唯一封装（唯一 include <librio.h> 的 TU）
├── terminal_view.h/.cpp     Terminal_view : ui::Widget（渲染/输入/选区/回看）
└── （Lua 绑定在 src/script/terminal_bindings.*）
xmake/targets/terminal.lua   static library "terminal"
```

`rio.h` 只暴露中立类型（`Cell`/`Cursor`/`Selection`/`Key_event`/`Palette`），
style bit、光标形状、键 tag 用 `static_assert` 钉住 librio 的常量；升级依赖
只改 `rio.cpp`。

## 4. 与 App 的接线（设计稿之外）

现有 `ui::Panel` 只承载 `Widget` 的 `render/key_layer/on_mouse_press`；面板
聚焦时文本输入被整体屏蔽。终端需要接管任意按键与文本，因此：

- `ui::Widget` 新增：
  - `Key_result on_key(const key::Key&)`（`not_consumed` / `consumed` /
    `consumed_with_text`）；
  - `on_text_input`、`wants_text_input`；
  - `on_mouse_press` 增加 click 次数与 mods；`on_mouse_drag/release`。
- `Panel` 逐个转发（App 只面对 Panel）。
- `App::dispatch_key` 的面板分支：面板键层 → `owner->on_key` → 既有守卫/base。
  `consumed` 时 `arm_swallow(k)` 吃掉配对 text；`consumed_with_text` 时不吞，
  等平台 text event 路由给 widget。
- `App::handle_event(text_input)`：面板拥有键盘时把提交文本交给
  `on_text_input`；`text_editing` 对想要文本的面板保留 preedit 状态（用于
  抑制组合期间的原始键），但不绘制组合串。
- `sync_text_input`：`wants_text_input()` 的面板同样打开 SDL 文本输入（IME）。
- 唤醒：librio 的 IO 线程回调只置原子并调 `sdl::push_wakeup()`（新增的
  `SDL_RegisterEvents` 用户事件）；隐藏时由面板的可见标志拦截，避免后台输出
  唤醒 UI。`App` 的 wait 超时保持 250ms，输出延迟由唤醒事件压到一帧。
- 布局：`make_default_panel_layout` 变
  `row{ files, column{ editor(3), terminal(1), output(1) } }`；terminal 与
  output 默认隐藏，隐藏叶不占空间。会话只持久化 tab，不受影响。
- 面板键层（Lua `default_keys.lua` + C++ 孪生）：`<esc>`、`ctrl-shift-c/v`、
  `shift-<pgup>/<pgdn>`、滚轮、`ctrl-<tab>`/`ctrl-shift-<tab>`、`<f6>`/
  `shift-<f6>`、`ctrl-`` 切换。**其余键全部进入 shell**：Ctrl-W 保留
  字删除（设计稿的 `tab_close` 行是陷阱，未采用）。
- 状态栏：终端聚焦时显示 `TERM` 段。

## 5. 渲染与颜色

- 后端只有实色 `draw_text`，没有字体样式：粗体用提亮、dim 用压暗、下划线/
  删除线用 1px 实线、反显交换 fg/bg；斜体不合成（等宽字体无 italic face）。
- 调色板：xterm 16 色 + 主题覆盖 `terminal.foreground/background/cursor/
  selection/status`（`default_theme` 与 `dark.json` 可省略，省略即内置值）。
  `rio_set_colors` 是进程级，引擎创建/主题应用时各设一次。
- 回看时右上角显示 `[+N]`；光标按 DECSCUSR 形状绘制，滚动历史中隐藏。
- 进程退出：最后屏保留，底部提示 `process exited — Enter restarts`。

## 6. Lua API

| API | 说明 |
|---|---|
| `otter.terminal.open()` | 显示+聚焦，未启动则拉起 shell（工作目录 = workspace） |
| `otter.terminal.close()` | 终止 shell 并隐藏（toggle 隐藏但保留进程） |
| `otter.terminal.running()` | 进程是否运行 |
| `otter.terminal.send(text)` | 原样写入 PTY（不追加换行） |
| `otter.terminal.spawn(shell, dir?)` | 换 shell / 目录重启；空串 = 平台默认 |

命令：`toggle_terminal_panel`（base `ctrl-``）、`terminal_open/close/restart/
copy/paste/scroll_up/down/page_up/page_down`，均可重绑。

## 7. 测试

- `tests/terminal_test.cpp`：键/mod/UTF-8 映射（默认跑）；真实 PTY 冒烟
  （`OTTER_TERMINAL=1`，librio spawn `/bin/sh`/`cmd.exe` 后读回 `hello`）。
- `tests/terminal_app_test.cpp`：内置面板存在且隐藏（默认跑）；open/close/
  toggle 生命周期与焦点（`OTTER_TERMINAL=1`）。
- `otter.lua` 类型面由 manifest 生成（`xmake gen-lua-types`）。
- 三平台全量测试 + 两个 gated 套件在三个车道各跑一次。

## 8. 已知限制

- 备用屏滚轮走 librio 的 alternate-scroll / 鼠标报告；阶段 15 不处理程序
  主动鼠标上报（除滚轮外），选区是宿主侧。
- 无搜索、无超链接、无终端主题/字体配置（阶段 16）。
- librio 升级：改 `xmake/packages/librio.lua` 的版本/hash，适配只落在
  `src/terminal/rio.cpp`（`static_assert` 会先抓住常量漂移）。
- 构建机需要 Rust 工具链（README 已注明）；CI 的 GitHub runner 自带 rustup，
  但首次会下载 tag 钉住的工具链，xmake 包缓存命中后不再编译。
