# 阶段 20：Lua 插件生态（权限、目录与 workspace）

本阶段在既有单 `lua_State` 插件系统上叠加权限声明、身份作用域、插件目录与
workspace 插件根。**权限是契约/护栏，不是安全沙箱**：Lua 标准库
`os`/`io`/`package`/`debug` 保持全开，任何插件都能绕过权限模型。它提供的是
“误用即报错”、可审计的声明，以及 workspace 根的显式信任边界。

## 信任与声明

| 单元 | owner id 前缀 | 权限来源 | 默认 |
|---|---|---|---|
| builtin 资产（`modal_vim.lua`、`modes/*.lua` 等） | `builtin:` | 内置信任 | 全权限 |
| builtin 根插件（`<resource_root>/plugins/*`） | `builtin-plugin:` | 内置信任 | 全权限 |
| 用户根插件（`<config_dir>/plugins/*`） | `user-plugin:` | 声明 | 零权限 |
| workspace 根插件（`<workspace>/.otter/plugins/*`） | `workspace-plugin:` | 信任 + 声明 | 未信任不 probe |
| 用户 `init.lua` | `user-config:` | 声明 | 零权限 |
| host / C++ / 测试直接 `safe_script` | `""` | 隐式 | 全权限 |

声明优先级：

```text
builtin 信任
  > manifest.permissions（字段存在，包括显式空数组）
  > otter.plugin.define{ permissions = {...} }
  > 文件头 -- @permissions: a, b
  > 空集
```

- 目录插件写 `manifest.json`；单文件插件可写 `define.permissions`；所有文件
  都可写头部指令。未知权限名是加载错误（抓错别字），不是静默忽略。
- `manifest.json` 的 v2 字段：`type`（仅 `"lua"`；`"mixed"` 拒绝）、
  `permissions`、`dependencies`（并入 `requires` 链）、
  `min_otter_version`（严格 semver，低于当前版本即清单错误）。
- 未声明且调用特权 API 时抛出结构化错误：

```text
permission denied: <api> requires '<permission>' (owner '<id>';
declare it in manifest permissions or -- @permissions:)
```

  所有受控入口都走这一条错误（内部经 `guarded` 的值契约 API 对
  `Permission_denied` 单独重抛，不再折成 `false`）。manifest 的
  `permissions` 字段存在时它是权威来源，头部指令（即使有拼写错误）会被忽略。

## 权限分类

| 权限 | 约束面（摘要） |
|---|---|
| `filesystem_read` | `file.exists/current_path`、`filetree.*` 查询、`font.list` |
| `filesystem_write` | `file.new/rename/delete/copy/move`（蕴含 read） |
| `document_write` | `doc:insert/erase`、`otter.buffer.insert/erase`、`lsp.rename/format/code_action` |
| `editor_control` | `tab.*`、`editor.select_ranges/set_caret/...`、`filetree.open` |
| `ui_control` | `panel.*`、`layout.*`、`message.*`、`prompt.ask`、`output.*`、`fuzzy.*` 控制面、`keymap.*`、`state.*`、`mode.define`（带 keys） |
| `workspace_control` | `workspace.set_root/switch`、`filetree.set_root` |
| `clipboard_write` | `clipboard.set` |
| `process_spawn` | `terminal.*`、`lsp.register_server`、`language.register`、`git.run_shell_async` |
| `git_read` | `git.status/diff/refresh_status/panel_selection/...`、只读 argv 的 `run_async`（`-c`/`--config-env`/`--exec-path`/`-p`/`--paginate` 一律不算只读） |
| `git_write` | typed git 写、`commit_editor`/`edit_lock`、非只读 argv（蕴含 read） |
| `git_network` | `git.fetch/push`；`pull` 另需 `git_write` |
| `session_write` | `session.save/restore/clear` |

注册类（`hook.add`、`slot.register`、`rules.register`、`command.register`、
`filetree.action`、`plugin.define/load`）、内存配置（`config.*`）、日志/通知
（`log.*`、`output.*`、`time.*`）与只读查询不设权限；回调运行时按注册 owner
检查。

已知绕过（文档明确保留）：stdlib、`otter.command.execute` 的间接命令、
`otter.git.menu` 的声明式命令引用、通过 `otter.config` 共享函数（调用者
owner 不变）。git 侧的仓库/全局配置（`diff.external`、diff driver/textconv、
`core.fsmonitor`、filter driver、签名程序）本身可在只读子命令下触发外部
helper；`git_read` 只约束 argv 分类（并拒绝 `--ext-diff`/`--textconv`/
`--filters`/`--show-signature`/`--help`/`tag --verify` 等显式开关），不
隔离仓库配置。

## 身份作用域

`Owner_stack` + RAII `Plugin_scope`：每个 Lua 文件在自身 owner 下运行；命令、
hook、slot、rule、menu action、mode 生命周期/`auto_enable`、prompt、M-x
filter、git 完成回调都在注册时捕获 owner、调用时重新压栈。宿主回调压入空
owner，能遮蔽外层插件身份。规则回调用 C++ 闭包包装，插件无法通过 Lua 可见
入口伪造 `builtin:`。

## 插件目录与持久化

- `Plugin_registry` 是 sol-free 的目录：每个 unit 记录 id/root/路径/版本/
  描述/权限/来源/loaded/lazy/overridden/stale/error。`otter.plugin.list/info`
  与 `otter.plugins.all` 读取同一批行。
- 启用/禁用写入 `<config_dir>/plugins.json`
  （`{"version":1,"disabled":[...]}`，按 owner id；未知 id 原样保留）。
  `load_all` 每次重读；`OTTER_NO_PLUGIN_STATE` 改为纯内存。
- 只有 `user-plugin:` / `workspace-plugin:` 可切换；builtin 与 `user-config`
  不可切换，也不会被 `plugins.json` 影响。

## workspace 插件根

- 路径 `<workspace>/.otter/plugins`，扫描顺序最后（builtin < user <
  workspace，同名后者胜出；被禁用的高优先级副本不遮蔽低优先级副本）。
- 默认不信任：未信任时只把发现的条目写进目录（`error` 说明
  “workspace plugins are not trusted”），不 probe、不加载。
- 信任来源：
  - `<config_dir>/workspaces/<sha256(canonical root)>.trust.json`
    （`otter.plugin` 管理面/信任流程写入）；
  - 会话级 `OTTER_TRUST_WORKSPACE=1`（任意当前 workspace）或路径值（只信任
    该根），不写文件。
- 切换 workspace 不自动 reload：loader 的新根立即生效于下一次扫描，旧根的
  workspace 记录标 `stale`，直到显式重载。
- `OTTER_NO_WORKSPACE_PLUGINS` 完全关闭 workspace 扫描。

## Lua 管理面

```lua
otter.plugin.list()                  -- 目录行数组
otter.plugin.info(id_or_name)        -- 单行或 nil
otter.plugin.set_enabled(id, enabled)-- 仅 host/builtin/init.lua；持久化
otter.plugin.reload()                -- 延迟到下一次 tick，避免在 Lua 栈内销毁状态
otter.plugin.workspace_trusted(root?)-- 只读
otter.plugin.trust_workspace(root?)  -- 仅 host/builtin/init.lua；写信任文件
otter.plugin.install(source, overwrite?) -- 复制本地目录/单文件插件到 config_dir
otter.plugin.remove(id)              -- 删除 user-plugin 的已安装副本
```

`set_enabled`/`reload` 对 `user-plugin:`/`workspace-plugin:` 调用者返回
`false`（插件不能管理自身，避免加载期自我重载死循环）。`otter.plugins.*`
保留为兼容别名面（`all/pending_count/enable/disable`）。

## 环境开关

| 变量 | 作用 |
|---|---|
| `OTTER_NO_PLUGIN` | 关闭 builtin 资产与 builtin 插件根 |
| `OTTER_NO_CONFIG` | 关闭用户 `init.lua` 与用户插件根 |
| `OTTER_NO_WORKSPACE_PLUGINS` | 关闭 workspace 根扫描 |
| `OTTER_NO_PLUGIN_STATE` | 不读写 `plugins.json` 与信任文件（纯内存） |
| `OTTER_TRUST_WORKSPACE` | 本次会话信任当前 workspace（不写文件） |

## 当前状态与后续

已落地：manifest v2、权限声明/优先级、owner 栈、能力执行、目录、`plugins.json`
持久化、workspace 根与信任、`otter.plugin.*` 管理 API、依赖并入 requires、
`Plugin_view` 管理面板（`Plugins` 命令族，dashboard 的 “Manage plugins...” 入口，
j/k/Enter/i/d/r/q/esc 键位，未信任 workspace 的合成信任行；`i` 打开安装路径
提示并在目标已存在时弹替换确认，`d` 对选中的 user-plugin 行弹确认卡删除已安装
副本，二者与 Lua API 共用 `plugin_admin` 实现并走延迟重载）、dashboard/管理
面板的悬空指针清理、启动与 workspace 切换时的 workspace 信任卡片（每个
canonical 根每会话一次；信任写入信任文件并触发一次 host 侧 reload；切换本身不
自动 reload，旧根记录标 `stale`）、`otter.plugin.install/remove`（本地目录/单文件
插件安装与用户插件删除，写 config_dir 后延迟重载）。

计划内的 WP1–WP9 已闭环。三平台真机复验（2026-12-15）全绿：

- Linux：`xmake test -y` 46/46 目标通过。
- macOS（arm64，Xcode 27.2 SDK）：全量 46/46 通过（多轮）。
- Windows Server 2025（MSVC 14.44）：`xmake test -y -v` 46/46 通过。
- ASan 车道（`build-asan` + `tests/lsan.supp`）：全量 46/46 通过（复跑确认；一次并行运行出现过 `test_script` 单例超时，单跑与全量复跑均绿，属并行墙钟抖动）。

复验顺带修掉的跨平台问题：sol2 在 macOS SDK 下不定义 `sol::nil`/`sol::type::nil`
（统一改用 `sol::lua_nil`/`sol::type::lua_nil`）、`git stash show` 不转发
`--src-prefix/--dst-prefix`（改用 `-c diff.noprefix=false` 覆盖）、分叉分支上
无集成策略的 `git pull` 被 git 拒绝（无配置时回退 `--no-rebase` 合并语义）、
headless（dummy 视频驱动）下原生保存/打开对话框会阻塞测试（改为立即取消）、
以及测试自身的 BSD `printenv` 单参数与 Windows 路径转义假设。
