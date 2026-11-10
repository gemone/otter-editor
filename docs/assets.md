# 资源归属与安装布局

四类（外加主题与内置插件）内容的加载者、加载时机、失败行为各不相同，
所以不共用一个 `resources/` 顶层目录：**源码里资源跟着模块走，安装目录里按
加载者归位**。下面这张表是唯一的对照表；新增资源时先在这里找到它的加载者。

| 内容 | 归属模块 | 加载者 | 加载时机 | 缺失 / 失败行为 | 源码位置 | 安装位置 |
|---|---|---|---|---|---|---|
| `highlights.scm` | syntax | `Syntax_engine::load_query`（先查 runtime 注册表，再查 `runtime/queries/<lang>/`） | 文档打开、语言确定时 | 该语言无语法高亮；每个语言每会话一条 warning（`warned_languages_`），解析不受影响 | `src/syntax/queries/<lang>/highlights.scm` | 构建/测试目录：`<exe>/runtime/queries/<lang>/highlights.scm`（B 阶段安装版：`<root>/queries/`） |
| `otter.lua`（类型定义） | script 的下游工具 | lua-language-server（通过生成的 `config.lua` 的 `workspace.library`；Otter 自身从不读取） | `.lua` 文档打开、LSP 启动时 | Otter 运行不受影响；`otter.lua` 不存在时 App 记一条 warning，并注册不带类型库的服务 | `src/script/lua-types/otter.lua` | `<exe>/types/otter.lua`（+ 构建期生成的 `config.lua` 模板） |
| `modal_vim.lua`、`shared.lua`、`modes/*.lua` | script | `ScriptLoader::load_all`（`OTTER_NO_PLUGIN` 关闭时） | 启动时；`default_keymap.lua` 额外在 `init.lua` 失败回滚后加载 | 逐文件快照回滚，C++ 默认行为保留；显式根缺少某个资源时每个资源一条 warning；空根（barebones 二进制）完全静默 | `src/script/builtin/` | `<exe>/builtin/{modal_vim.lua,shared.lua,default_keymap.lua,modes/*.lua}` |
| 主题调色板 | render | `App` 构造时 `render::load_theme`（`OTTER_THEME` 优先） | 启动时 | 缺失/解析失败 -> 内置默认调色板，`themes/dark.json` 只做覆盖 | `src/render/themes/dark.json` | `<exe>/themes/dark.json` |
| 内置插件（B 阶段） | PluginLoader（未实现） | `PluginLoader::load_builtin_plugins`（未实现） | 启动时 | B 阶段定义 | `src/script/plugins/`（B 阶段） | `<exe>/plugins/`（B 阶段） |

## 加载顺序与路径解析

`ScriptLoader::load_all(base_dir)` 的契约保持不变，`base_dir` 是**可执行文件
目录**；loader 内部用 `std::filesystem::path` 拼出资源路径：

1. `<base>/builtin/modal_vim.lua`（全局环境，先加载，用户配置可覆盖）
2. `<base>/builtin/shared.lua`（内置 mode 共用的辅助模块，显式预载，
   不依赖目录顺序）
3. `<base>/builtin/modes/*.lua`（按文件名排序注册）
4. 用户 `init.lua`（`OTTER_CONFIG` 或 `<config_dir>/init.lua`）
5. 失败回滚后 `<base>/builtin/default_keymap.lua`（C++ 默认键位的 Lua 孪生）
6. `<config_dir>/plugins/` 扫描（eager 立刻加载，lazy 等触发器）

`base_dir` 为空时，上述路径相对当前工作目录解析（`builtin/...`），并且缺失
资源不告警——这是裸二进制/测试的约定。显式传入的非空根缺少预期资源时，每个
资源记一条 `builtin asset missing: ...`，启动继续。

## 构建期资源拷贝（xmake）

每个加载者对应一个模块，拷贝之间互不依赖：

| 模块 | 函数 | 拷贝 |
|---|---|---|
| `xmake/modules/script_assets.lua` | `ship_builtin` | `src/script/builtin/**` -> `<targetdir>/builtin/` |
| 同上 | `ship_types` | `src/script/lua-types/*.lua` -> `<targetdir>/types/`（并生成 `config.lua` 模板） |
| `xmake/modules/render_assets.lua` | `ship_themes` | `src/render/themes/*.json` -> `<targetdir>/themes/` |
| `xmake/modules/grammars.lua` | `ship_grammars` | `src/syntax/queries/<lang>/highlights.scm` -> `<targetdir>/runtime/queries/<lang>/`（仓库内的查询优先于 grammar 包自带的） |
| `xmake/modules/test_assets.lua` | `ship_script_assets`、`ship_grammar_fixture`、`ship_examples` | 测试二进制的脚本资源/语法夹具/示例配置 |

`test_lsp`、`test_config`、`test_script`、`test_app` 都通过
`ship_script_assets` 拿到 `builtin/` 与 `types/`；没有哪个测试需要主题。

## B 阶段（尚未实施）

- PluginLoader：`src/script/plugins/<name>/{manifest.json,init.lua}`，启动时
  加载内置插件，与用户插件同构。
- 安装版资源根：`OTTER_RESOURCE_DIR`（默认取可执行文件目录），安装时四条独立
  的 `add_installfiles` 分别把 `queries/`、`types/`、`builtin/`、`plugins/`
  拷到安装根下；不合并成一条，避免掩盖"它们由不同加载者消费"。
- `runtime/queries/`（构建/测试目录）与安装版 `queries/` 的差异需要随
  PluginLoader/安装规则一起定义。
