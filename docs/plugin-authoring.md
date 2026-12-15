# Lua 插件编写指南

Otter 的插件就是 Lua 文件。本文是写插件时的速查：文件放哪、权限怎么声明、
身份如何传递、怎么开关和信任。权限模型的完整设计见
[phase20-plugins.md](phase20-plugins.md)，资源目录与安装位置见
[assets.md](assets.md)。

## 先看清楚：这不是沙箱

权限声明是**契约和护栏**，不是安全隔离。Lua 标准库 `os`/`io`/`package`/`debug`
保持全开，任何插件都能绕过权限模型。它做的是三件事：误用特权 API 时立刻报错、
让"这个插件要什么权限"可审计、以及给 workspace 里的插件加一道显式信任边界。
不要把权限表当成对抗恶意代码的防线。

## 目录与文件布局

插件根有三处，启动时按内置 → 用户 → workspace 的顺序扫描：

| 根 | 路径 | 开关 |
|---|---|---|
| 内置 | `<resource_root>/plugins` | `OTTER_NO_PLUGIN` |
| 用户 | `<config_dir>/plugins` | `OTTER_NO_CONFIG` |
| workspace | `<workspace>/.otter/plugins` | `OTTER_NO_WORKSPACE_PLUGINS`（且需先信任） |

同名插件后者覆盖前者（workspace > user > builtin）。

- **目录插件**：`<name>/init.lua` 即可，不写 manifest 也能加载。要带版本、
  描述或权限声明时加一个 `manifest.json`：

  ```json
  {
    "name": "wordcount",
    "version": "1.0.0",
    "description": "Count words, lines and bytes in the focused buffer",
    "type": "lua",
    "permissions": ["ui_control"],
    "entry": "init.lua"
  }
  ```

  `name` 必填，限定 `[A-Za-z0-9_-]+`，且必须等于所在目录名（目录就是身份）。
  `entry` 默认 `init.lua`，必须是留在插件目录内的相对路径。manifest v2 的
  `type` 目前只接受 `"lua"`（`"mixed"` 会以"不支持本地插件"拒绝）、
  `permissions` 是字符串数组、`dependencies` 里的插件名会并入 `requires` 链、
  `min_otter_version` 是严格 semver（低于当前版本即清单错误）。manifest 无效
  只跳过这一个插件并记一条 warning，兄弟插件不受影响。

- **单文件插件**：插件根下的 `<name>.lua`（名字取文件名去扩展名），没有
  manifest 可放，用 `otter.plugin.define` 声明属性和权限：

  ```lua
  otter.plugin.define{
    permissions = { "ui_control" },
    ["for"] = { ".md" }, -- 有触发器就是懒加载；"for" 是 Lua 关键字，需方括号
  }
  ```

- **懒加载还是立即加载**：`otter.plugin.define` 里写了 `for`（按扩展名或 major
  mode 触发）、`on`（首个 hook）、`cmd`（`otter.command.execute` 未命中时）或
  `keys`（按键序列）任一触发器，插件就等首次命中再执行文件主体；一个触发器都
  没有则是 eager，启动时在 `init.lua` 之后按 `priority`（默认 50，小的先）加载。
  目录插件同样可以调用 `otter.plugin.define`。

完整示例见 [`examples/plugins/wordcount/`](../examples/plugins/wordcount/)：
它由 `manifest.json` + eager 的 `init.lua` 组成，注册 `wordcount` 命令，从 M-x
调用，只做只读 buffer 统计并用 `otter.message.post` 弹出结果（因此只申请
`ui_control`）。懒加载的例子见 `examples/plugins/todo/`。

## 权限声明

声明优先级从高到低：

```text
builtin 信任
  > manifest.permissions（字段存在，包括显式空数组）
  > otter.plugin.define{ permissions = {...} }
  > 文件头 -- @permissions: a, b
  > 空集
```

- 只有 `user-plugin:`、`workspace-plugin:` 和 `user-config:`（`init.lua`）走
  声明；内置资产和内置插件根自带全权限。
- manifest 里写了 `"permissions": []` 就是明确声明零权限，仍然压过
  `define` 和头部指令；字段存在本身就表示"作者说了算"。
- 头部指令 `-- @permissions: a, b` 必须位于文件开头的注释块中：可以跳过空行、
  普通注释和 shebang，遇到第一个可执行行或块注释就停止扫描。目录插件可以
  manifest 和头部指令都写：manifest 有 `permissions` 字段时以它为准，缺这个
  字段才回落到指令；两处一致可以防止日后删字段时权限悄悄归零。
- 未知权限名是加载错误，不会静默忽略——用来抓拼写错误。
- 蕴含关系：`filesystem_write` 自动通过 `filesystem_read` 检查；
  `git_write`、`git_network` 自动通过 `git_read` 检查。
- 未声明就调用特权 API 会抛出结构化错误（所有受控入口一致，不再有
  “静静返回 false” 的例外）：

  ```text
  permission denied: <api> requires '<permission>' (owner '<id>';
  declare it in manifest permissions or -- @permissions:)
  ```

12 个权限名：

| 权限 | 约束面（一句话） |
|---|---|
| `filesystem_read` | 读取文件和查询目录（`file.exists`、`filetree` 查询、`font.list` 等） |
| `filesystem_write` | 新建/改名/删除/复制/移动文件（蕴含 `filesystem_read`） |
| `document_write` | 修改文档内容（`doc:insert/erase`、`otter.buffer.insert/erase`、LSP 重命名/格式化） |
| `editor_control` | 操作编辑会话与标签（`tab.*`、`editor.select_ranges/set_caret`、`filetree.open`） |
| `ui_control` | 控制界面与消息（`panel.*`、`layout.*`、`message.*`、`prompt.ask`、`keymap.*`、`state.*`、带 `keys` 的 `mode.define`） |
| `workspace_control` | 切换或设置 workspace / 文件树根（`workspace.set_root/switch`、`filetree.set_root`） |
| `clipboard_write` | 写系统剪贴板（`clipboard.set`） |
| `process_spawn` | 启动外部进程或注册终端/语言服务（`terminal.*`、`lsp.register_server`、`language.register`、`git.run_shell_async`） |
| `git_read` | 读取 git 状态、差异和只读 argv |
| `git_write` | 执行 git 写操作、commit 编辑器与编辑锁（蕴含 `git_read`） |
| `git_network` | 访问 git 远端（`fetch`/`push`；`pull` 还需 `git_write`；蕴含 `git_read`） |
| `session_write` | 保存、恢复或清空会话语料（`session.save/restore/clear`） |

注册类与只读接口不设权限：`hook.add`、`slot.register`、`rules.register`、
`command.register`、`filetree.action`、`plugin.define/load`、`config.*`、
`log.*`、`time.*` 以及只读查询。回调在运行时按注册它的 owner 检查权限。

## 身份与回调

每个 Lua 文件都在自己的 owner id 下运行；owner id 由来源前缀加名字组成：

| 来源 | owner id 前缀 | 默认权限 |
|---|---|---|
| 内置资产（`modal_vim.lua`、`modes/*.lua` 等） | `builtin:` | 内置信任，全权限 |
| 内置根插件 | `builtin-plugin:` | 内置信任，全权限 |
| 用户根插件 | `user-plugin:` | 按声明，默认零权限 |
| workspace 根插件 | `workspace-plugin:` | 信任 + 按声明，未信任不 probe |
| 用户 `init.lua` | `user-config:` | 按声明，默认零权限 |
| host / C++ / 测试直接 `safe_script` | 空前缀 | 隐式全权限 |

引擎用 `Owner_stack` 加 RAII 的 `Plugin_scope` 传递当前身份。命令、hook、slot、
rule、menu action、mode 生命周期与 `auto_enable`、prompt 回调、M-x filter、git
完成回调都会在注册时捕获 owner，调用前重新压栈——所以权限检查看到的是**实际
运行的代码**，而不是碰巧触发它的调用者。宿主自己的回调压入空 owner，能遮蔽外层
插件身份；规则回调由 C++ 闭包包装，插件无法通过 Lua 可见入口伪造 `builtin:`。

## 管理接口

```lua
otter.plugin.list()                   -- 所有已发现单元的 row 数组
otter.plugin.info(id_or_name)         -- 单行，或 nil
otter.plugin.set_enabled(id, enabled) -- 仅 host / builtin / init.lua 可调用
otter.plugin.reload()                 -- 请求整棵 Lua 重载，延迟到下一 tick
otter.plugin.workspace_trusted(root?) -- 只读：workspace 根是否已信任
otter.plugin.trust_workspace(root?)   -- 仅 host / builtin / init.lua 可调用；
                                      -- 当前 workspace 会在下一 tick 重载
otter.plugin.install(source, overwrite?) -- 把目录或单文件插件复制进
                                         -- <config_dir>/plugins，下一 tick 重载
otter.plugin.remove(id)               -- 删除 user-plugin 的已安装副本并重载
```

`install` / `remove` 与 `set_enabled` 共用同一调用者门禁，并且只操作
`<config_dir>/plugins` 下的用户插件；`remove` 拒绝 `builtin-*`、workspace 和
`user-config:` id，名字必须是 `[A-Za-z0-9_-]+`。插件管理面板（`Plugins`）把这两项
也接到了 UI：`i` 输入本地路径安装（同名目标已存在时先弹替换确认），`d` 对选中的
user-plugin 行弹确认卡删除已安装副本；面板与 Lua API 共用同一份
`install_plugin` / `remove_plugin` 实现，成功后都延迟到下一 tick 重载并保持面板
打开。目录形式（`<name>/`）与单文件形式（`<name>.lua`）视为同一个
`user-plugin:<name>`：任一形式已存在都算“已安装”，覆盖安装另一种形式会移除旧
副本；安装临时的 `.installing-*` / `.old-*` 隐藏条目不会被插件扫描当作插件加载，
下一次安装会顺手清理这批隐藏残留。裸目录/单文件插件的目录名或文件主名仍可
使用任意非隐藏名字（加载器只跳过以 `.` 开头的条目）；manifest 的 `name` 与安装
API 的身份名仍要求 `[A-Za-z0-9_-]+`。

row 包含 `id`、`name`、`version`、`description`、`path`、`root`、
`workspace_root`、`permissions`、`permissions_source`（`builtin` / `manifest` /
`define` / `directive` / `none`）、`enabled`、`loaded`、`lazy`、`trusted`、
`overridden`、`stale`、`error`。

`set_enabled` 只对 `user-plugin:` 和 `workspace-plugin:` 生效，并写入
`plugins.json`；builtin 与 `user-config` 不可切换。插件调用方的
`set_enabled` / `reload` 一律返回 `false`（避免加载期自我重载或插件关掉自己）。`reload()` 只是
请求重载，真正销毁 Lua 状态在下一 tick，不在当前 Lua 栈内。旧的
`otter.plugins.all/pending_count/enable/disable` 仍保留为兼容别名。

## workspace 插件与信任

workspace 根固定是 `<workspace>/.otter/plugins`。默认**不信任**：未信任时只会
把发现的条目写进 catalog（`error` 为 "workspace plugins are not trusted"），
不 probe 也不加载。信任来源有两类：

- 持久化信任：`<config_dir>/workspaces/<sha256(canonical root)>.trust.json`。
  启动或 workspace 有候选项时会弹信任卡；Plugins 管理面板里也有合成的信任行
  （Enter 信任）。
- 会话级信任：`OTTER_TRUST_WORKSPACE=1` 信任当前 workspace，或设为某个路径时
  只信任那个根；不写任何文件。

切换 workspace 不会自动 reload：新根在下一次扫描才生效，旧根的 workspace 记录
标成 `stale`，直到显式重载。

## 持久化与环境开关

`<config_dir>/plugins.json` 记录启停状态：

```json
{"version":1,"disabled":["user-plugin:foo"]}
```

按 owner id 记录，未知 id 原样保留；每次 `load_all` 都会重读。

| 环境变量 | 作用 |
|---|---|
| `OTTER_NO_PLUGIN` | 关闭内置资产（`modal_vim.lua`、modes 等）与内置插件根 |
| `OTTER_NO_CONFIG` | 关闭用户 `init.lua` 与用户插件根 |
| `OTTER_NO_WORKSPACE_PLUGINS` | 完全关闭 workspace 插件根扫描 |
| `OTTER_NO_PLUGIN_STATE` | 不读写 `plugins.json` 与 workspace 信任文件（纯内存） |
| `OTTER_TRUST_WORKSPACE` | 本次会话信任当前 workspace（`1`）或指定根路径，不写文件 |

内置根与用户根指向同一目录（开发树里 `config_dir == 可执行文件目录`）时只扫描
一次；`OTTER_NO_PLUGIN` / `OTTER_NO_CONFIG` 任一存在都会抑制这次扫描。

## 延伸阅读

- [phase20-plugins.md](phase20-plugins.md)：权限分类细节、已知绕过、目录与信任
  的实现状态。
- [assets.md](assets.md)：插件与内置资产的安装位置、`OTTER_RESOURCE_DIR`、
  构建期拷贝。
- [`examples/plugins/wordcount/`](../examples/plugins/wordcount/)：manifest v2
  目录插件与只读 buffer API 的最小完整示例。
