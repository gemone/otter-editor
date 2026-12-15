# 资源归属与安装布局

四类（外加主题与内置插件）内容的加载者、加载时机、失败行为各不相同，
所以不共用一个 `resources/` 顶层目录：**源码里资源跟着模块走，安装目录里按
加载者归位**。下面这张表是唯一的对照表；新增资源时先在这里找到它的加载者。

| 内容 | 归属模块 | 加载者 | 加载时机 | 缺失 / 失败行为 | 源码位置 | 安装位置 |
|---|---|---|---|---|---|---|
| `highlights.scm` | syntax | `Syntax_engine::load_query`（先查 runtime 注册表，再按 `OTTER_RUNTIME_DIR` → `<OTTER_RESOURCE_DIR>/queries` → `<exe>/runtime/queries/` → cwd 依次找） | 文档打开、语言确定时 | 该语言无语法高亮；每个语言每会话一条 warning（`warned_languages_`），解析不受影响 | `src/syntax/queries/<lang>/highlights.scm` | 构建/测试目录：`<exe>/runtime/queries/<lang>/highlights.scm`；安装版：`<root>/queries/<lang>/`（`OTTER_RESOURCE_DIR` 指向 `<root>`） |
| `otter.lua`（类型定义） | script 的下游工具 | lua-language-server（通过生成的 `config.lua` 的 `workspace.library`；Otter 自身从不读取） | `.lua` 文档打开、LSP 启动时 | Otter 运行不受影响；`otter.lua` 不存在时 App 记一条 warning（`OTTER_RESOURCE_DIR` 设置时指名 `<root>/types/otter.lua`——安装位置），并注册不带类型库的服务 | `src/script/lua-types/` | 构建/测试目录：`<exe>/types/otter.lua`（+ 构建期生成的 `config.lua` 模板）；安装版：`<root>/types/`（`OTTER_RESOURCE_DIR` 指向 `<root>`，设置时 exe 目录的 `types/` 不再消费） |
| `modal_vim.lua`、`shared.lua`、`modes/*.lua` | script | `ScriptLoader::load_all`（`OTTER_NO_PLUGIN` 关闭时） | 启动时；`default_keymap.lua` 额外在 `init.lua` 失败回滚后加载 | 逐文件快照回滚，C++ 默认行为保留；显式根缺少某个资源时每个资源一条 warning；空根（barebones 二进制）完全静默。`OTTER_RESOURCE_DIR` 设置时 `<root>/builtin/` 是唯一读取位置（缺失 warning 也指名安装位置），exe 目录不再消费 | `src/script/builtin/` | 构建/测试目录：`<exe>/builtin/{modal_vim.lua,shared.lua,default_keymap.lua,modes/*.lua}`；安装版：`<root>/builtin/` |
| 主题调色板 | render | `App` 构造时 `render::load_theme`（`OTTER_THEME` 优先） | 启动时 | 缺失/解析失败 -> 内置默认调色板，`themes/dark.json` 只做覆盖 | `src/render/themes/dark.json` | `<exe>/themes/dark.json` |
| 内置插件 | script | `ScriptLoader::scan_plugins` 三根扫描：内置根 `<resource_root>/plugins` 先探测，用户根 `<config_dir>/plugins` 次之，workspace 根 `<workspace>/.otter/plugins` 最后且仅在信任后探测；同名后者胜出。内置根由 `OTTER_NO_PLUGIN` 单独关，用户根由 `OTTER_NO_CONFIG` 单独关，workspace 根由 `OTTER_NO_WORKSPACE_PLUGINS` 单独关 | 启动时探测；eager 项在 `init.lua` 之后的一次 drain 里加载，lazy 项等触发器 | `manifest.json` 可选（裸 `<name>/init.lua` 照常加载）；无效 manifest 只跳过该插件——一条 warning，兄弟插件不受影响；加载失败照常回滚 + warning；未信任的 workspace 条目只进 catalog（`error` 说明原因），不 probe | `src/script/plugins/<name>/{manifest.json,init.lua}` | 构建/测试目录：`<exe>/plugins/`（`ship_plugins` 拷贝）；安装版：`<root>/plugins/` |

## 加载顺序与路径解析

`ScriptLoader::load_all(base_dir)` 的契约保持不变，`base_dir` 是**可执行文件
目录**；loader 内部用 `std::filesystem::path` 拼出资源路径：

1. `<base>/builtin/modal_vim.lua`（全局环境，先加载，用户配置可覆盖）
2. `<base>/builtin/shared.lua`（内置 mode 共用的辅助模块，显式预载，
   不依赖目录顺序）
3. `<base>/builtin/modes/*.lua`（按文件名排序注册）
4. 用户 `init.lua`（`OTTER_CONFIG` 或 `<config_dir>/init.lua`）
5. 失败回滚后 `<base>/builtin/default_keymap.lua`（C++ 默认键位的 Lua 孪生）
6. 插件扫描：内置根 `<resource_root>/plugins` 先探测、用户根
   `<config_dir>/plugins` 次之、workspace 根
   `<workspace>/.otter/plugins`（信任后）最后（eager 项在 `init.lua`
   之后的一次 drain 里加载，lazy 等触发器）

`base_dir` 为空时，上述路径相对当前工作目录解析（`builtin/...`），并且缺失
资源不告警——这是裸二进制/测试的约定。显式传入的非空根缺少预期资源时，每个
资源记一条 `builtin asset missing: ...`，启动继续。

`OTTER_RESOURCE_DIR` 是安装版的资源根（`<root>` = `share/otter`）：设置时
`queries/` 先查它，`plugins/`、`builtin/` 与 `types/` 则只查它——
`builtin_asset` 与 App 的 types 目录把 env 根当作唯一读取位置，命中或
缺失都指名它，exe 目录不再消费；未设置时 exe 目录回退。queries 的顺序
是 `OTTER_RUNTIME_DIR` → 资源根 `queries/` → exe
`runtime/queries/` → cwd。内置根与用户根相同
（config_dir == exe 目录的开发树形态）时只扫描一次，且
`OTTER_NO_PLUGIN` / `OTTER_NO_CONFIG` 任一存在都会抑制它。

## 构建期资源拷贝（xmake）

每个加载者对应一个模块，拷贝之间互不依赖：

| 模块 | 函数 | 拷贝 |
|---|---|---|
| `xmake/modules/script_assets.lua` | `ship_builtin` | `src/script/builtin/**` -> `<targetdir>/builtin/` |
| 同上 | `ship_types` | `src/script/lua-types/*.lua` -> `<targetdir>/types/`（并生成 `config.lua` 模板） |
| 同上 | `ship_plugins` | `src/script/plugins/*` -> `<targetdir>/plugins/`（os.filedirs 门：插件条目是目录，os.files 只匹配普通文件） |
| `xmake/modules/render_assets.lua` | `ship_themes` | `src/render/themes/*.json` -> `<targetdir>/themes/` |
| `xmake/modules/grammars.lua` | `ship_grammars` | `src/syntax/queries/<lang>/highlights.scm` -> `<targetdir>/runtime/queries/<lang>/`（仓库内的查询优先于 grammar 包自带的） |
| `xmake/modules/test_assets.lua` | `ship_script_assets`、`ship_grammar_fixture`、`ship_examples` | 测试二进制的脚本资源/语法夹具/示例配置 |

`test_lsp`、`test_config`、`test_script`、`test_app` 都通过
`ship_script_assets` 拿到 `builtin/` 与 `types/`；没有哪个测试需要主题。

## 内置插件与安装版资源根（已实施）

- 插件根有三处：内置根 `<resource_root>/plugins`（`OTTER_RESOURCE_DIR`
  设置时取它，否则可执行文件目录）先探测，用户根 `<config_dir>/plugins`
  次之，workspace 根 `<workspace>/.otter/plugins` 最后。同名插件后者胜出
  （后一次 probe 覆盖 pending 表项）；被禁用的高优先级副本不会遮蔽低优先级
  副本。三个开关各自只关自己：`OTTER_NO_PLUGIN` / `OTTER_NO_CONFIG` /
  `OTTER_NO_WORKSPACE_PLUGINS`；内置根与用户根相同时只扫描一次，且两个
  开关都需开启。
- 启用/禁用状态持久化在 `<config_dir>/plugins.json`
  （`{"version":1,"disabled":[...]}`，按 owner id 记录；未知 id 原样保留）。
  每次 `load_all` 重读该文件；`OTTER_NO_PLUGIN_STATE` 改为纯内存。
- workspace 根默认不信任：未信任时只把发现的条目写进 catalog（`error`
  说明原因），不 probe。信任来源：`<config_dir>/workspaces/<sha256(root)>.trust.json`
  或本次会话的 `OTTER_TRUST_WORKSPACE=1`（不写文件）；切换 workspace 不会
  自动 reload，旧根记录标 `stale`，直到显式重载。
- `manifest.json`（manifest v1，可选）：`name` 必填、限定
  `[A-Za-z0-9_-]+` 且必须等于所在目录名；`version`、`description`、`entry`
  可选字符串（默认 entry `init.lua`），entry 必须相对且不逃出插件目录。
  无效 manifest 只跳过该插件：一条 warning，兄弟插件不受影响；裸
  `<name>/init.lua`（无 manifest）照常加载。
- 安装版资源根：`OTTER_RESOURCE_DIR`（未设置时取可执行文件目录）。安装时
  四条独立的 `add_installfiles` 分别把 `queries/`、`types/`、`builtin/`、
  `plugins/` 拷到 `share/otter/` 之下；不合并成一条，避免掩盖"它们由不同
  加载者消费"。`builtin_asset` 设置时只读 `<root>/builtin/`（缺失
  warning 指名安装位置），未设置时 exe 目录回退。
- `runtime/queries/` 是构建/测试目录形态；安装版把 `queries/` 放在资源根
  一级（无 `runtime/` 段），查询查找顺序：
  `OTTER_RUNTIME_DIR/runtime/queries` → `<root>/queries` →
  `<exe>/runtime/queries` → cwd。
