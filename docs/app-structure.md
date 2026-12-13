# App 拆解与简化（进行中）

`App` 神对象的逐域拆解与简化。方案（含逐域简化契约）在
`.omc/state/stage16-fix-plan.md` 与计划文件；本文记录已落地的结构与剩余场景。

## 已落地的里程碑（全部三车道验证，按提交序）

| 提交 | 内容 |
|---|---|
| `9a3d7ec` | M0：app.cpp（13,648 行）按域拆成 9 个 TU + app_internal.h（detail:: 共享 helper）。脚本化切割，拼接还原 + nm 单定义两道证明。**TU 布局**：core（ctor/run/handle_event/service_timers/quit）、panes（窗格+标签全生命周期）、files（watcher+文件操作+保存作业+终端）、overlay（prompt/popups/fuzzy/browser 及其绘制）、lsp（landing+请求+hover+references+rename）、keys（setup_keymap+dispatch+宏）、draw（draw+layout+IME）、search、history（会话+线性历史+日志） |
| `49c2ada` | D0 清理：32×渲染期守卫→`blocked_in_render(what)`；v1/v2 遗留 restore 删除（107 行，只恢复 v3）；25 个 `using X = detail::X` 别名删除（136 处限定名）；getenv→构造期 4 个 bool |
| `35727ff`+`6d84159` | D1：`Pane_tabs` 值类型（src/app/pane_tabs.h）接管窗格标签列表的全部规则（erase_at 邻居规则、insert_at 选中、reorder 激活、id/ptr 查找）；三份手工修复块删除；`Tab::scroll` 双真相源删除（所有槽读各自窗格 scroll_by_tab；跨窗格第二视图在 load_file 共享分支做锚点移交）；sync_editor_focus 复用 sync_focused_pane_slot |
| `81e9c1a` | D8：restore_session 一次解算窗格映射（去重 id、降级落主窗格、布局先验证）→ 每窗格单循环开行记录 Tab* → 按映射直涂状态。按路径重匹配、两套去重集合删除 |
| `d155cea` | D4：`percent_of(done,total)` 归一四处百分比；`cancel_streaming_jobs()` 接管分发层 Esc 取消序列 |
| `a3dbec9` | D7 切片：draw 准备期零堆分配（span 栈数组 + 属性树成员复用 clear_all + focus_span 复用）；load_syntax lambda 删除（open_syntax_for 加 park_outgoing 参数） |
| `2fd2505` | D7 补：merge 标记扫描改走 `git::Conflict_scan` 分块扫描文档视图（`for_each_span`/`view_at`），draw 准备期零整档拷贝；`Conflict_region` 增 `theirs_begin` |
| `155e01b` | D9 清扫：browser_filter 死访问器删除 |
| `d3efdd0` | D5a：Cached_highlight 结构（编译缓存与查询键一体）；search_problem_ 单槽（通知写入时预制） |
| `a2dfde5` | D6 切片：Refs_band 带 Lsp_stamp，漂移判定走统一的 lsp_stamp_tab 谓词（uri 留给跳转、gen 计数器留给实例陈旧性） |
| `70faa3a` | D2 钉：命令目录金样测试（242 行 × name/category/desc + handler 在场断言；转换中曾丢 paste_before，钉先行拦截） |
| `ec22f3d`+`bdfa27e` | D2 阶段一/二：`Command_row` 表 + 单循环注册（app_keys.cpp 匿名空间：`Cat` 枚举 + `cat_name`；行体 = 成员作用域 `ap(&App::method, args...)` / `ed(&editor::Editor::method, args...)` 构造器，成员指针在成员作用域成形）。编辑原语 45 行 + 方法转发簇 52 行已入表（242 行中 97 行）；setup_keymap 内逐行 lambda 从 213 → ~65（均为多语句体，阶段三抬升）。paste_before 是唯一例外（调用期读系统剪贴板） |
| `0983098` | D2 阶段三：八个多语句体抬升为私有方法（quit_forget/cancel/open_mx/mx_confirm 留 keys，prompt_submit/filetree_menu 入 overlay，begin_block_select 入 draw，open_recent_other 入 history）；C-w 窗口族 + 文件操作 + workspace_switch 以 ap 行入表；两个槽位循环改 `std::bind_front`；六个 redirect 状态的注册尾部收进一个 `add_state` 缝。setup_keymap 1,365→1,198；金样字节级不变。**教训入档：ASan 车道配置未切回导致 `xmake test` 跑的是 ASan 二进制（无 LSAN_OPTIONS 必红 test_script）——每次验证批前先查 `asan =` 车道状态** |
| `cf02a1b`+`0a661e0` | D3 切片一：`Line_edit`（src/app/line_edit.h，纯 std）收编四套浮层的插入符数学——32 处重复表达式（四个表面各自的行体、四个 on_text_input 钩子、browser 的退格回退（自带 continuation lambda）、两个 TU 局部 helper）→ 一个类型。Mx/Prompt/Fuzzy_popup/Browser_popup 持有 Line_edit 成员（Prompt 字段 buffer→line，避免 .buffer.buffer）；test_line_edit 套件字符级钉住（ASCII/2/3 字节码点/边界钳制，按旧表达式写就）。净 −108；setup_keymap 1,198→1,114；金样不变 |
| `dc6f43d`+`f092d17` | D3 切片二：五面互替矩阵钉（fuzzy↔prompt↔browser 经命令层驱动；M-x 留给 config 套件的 run-loop 用例——调色板量宽需要 backend）→ `supersede_redirects()`/`enter_redirect(target)` 两段缝：四个 opener 各自手搓的互斥序列（已然漂移：open_mx 缺大半、各家重置的表面集合不一致）归一；open_popup 保留队列前置但走共享的切换半段。**行为对齐（有意为之，旧注释一直这么声称）：M-x 现在也关 LSP 面板、杀待决弦与 IME 前编辑**。open_prompt 36→6、open_fuzzy 47→28、open_browser 34→16；净 −30 |
| `b66c5a6` | D3 切片三：环绕选择数学收进 `detail::selection_next/prev`（调色板/查找器/文件管理器六行三份近似体；空表 no-op 形态，调色板不可达的退化分支随之消失——每次 refilter 都会重置索引）；20 个"守卫 + 单调用"行（output/terminal/list）走 `gv`/`gt` 构造器，与 ap/ed 并列。金样中段抓到生成器把 terminal_restart 标成 list（实为 panel）——钉再次先于一切拦下。净 −26 |
| `0dd0436` | D6 主体：`Request_slot`（detail::，纯 id 簿记，模板化 client 不引 lsp 头）收编七个特性的请求生命周期——发放（先 retire 后 issue，保住服务端 `$/cancelRequest` 先于新请求的顺序；实参求值序会把顺序翻掉，故不合成为一调用）、判定后 `clear()`、换缓冲 `clear()`、references 的两处代际点坍缩为单行 retire。25 个裸位点清零；七个 `std::uint64_t` 计数器 → 七个槽值。**gated `OTTER_LSP=1` 真 clangd 用例（28/28）在变换后的路径上跑过**。净 −14 |
| `184647b` | D5b 存储半场：14 个数据成员（13 个公共：query、whole-word/regex 粘性选项、超时、扫描引擎与快照、feed 位、两个防抖死线、高亮脏标、D5a 问题槽）→ 一个 `detail::Search_session` 值（注释随字段走）；Lua 旋钮与测试的访问器面保持函数形态，改路由进 session；replace 的 last_* 预填成员不动。**契约里的双匹配源删除刻意不在本笔——它改扫描行为，需要单独的钉与裁决**。app.h 声明侧 −33 行 |

## 关键不变量（改动前必读）

- 成员声明顺序是析构序：`script_` 最先声明（最后死，命令 lambda 持 sol 句柄）；
  `backend_` 在 `window_` 后；`tabs_` 先于借用它的面板/视图；`file_tree_` 先于
  `focus_manager_`；`panel_graveyard_` 在其后（只在 run/pump 帧缝经 reap_dead_panels
  收割，析构不得跑 Lua）；`Save_job` 的 thread 在结构体最后。
- 指针卫生：LSP 结果按 tab-id+revision 判定（引用带带 `stamp`）；卡片动作捕获 tab
  id；pending-keymap owner 按名字三元组重解析；渲染期 `render_phase_` 闩锁拒绝
  close/restore/split/move。
- 子系统不持 `App*`（ScriptEngine 是唯一文档化例外）；单槽 `std::function` 缝；
  sol/SDL 不进 App 头；`src/app/*.cpp` 由 xmake glob 自动收录。

## 剩余场景（按方案 D 编号）

- **D2**：setup_keymap（1,346 行、213 个 add_command lambda）→ 表驱动注册。
  **阶段一/二/三已落地（190/242 行入表；金样字节级不变）**；剩余都是 D3 领土：
  overlay 四套重复的插入符数学（mx/prompt/fuzzy/browser）与守卫型面板行
  （output/terminal/list/focus 的 null-guard lambda）——抬升会与 D3 的
  Line_edit/守卫构造器重复劳动，归并到 D3 一次做完。
- **D3**：四套浮层（popup/prompt、M-x、fuzzy、browser）统一到 Overlay 骨架。
  **切片一已落地（Line_edit 收编插入符数学）**；剩余：单一 supersede 体
  （open_fuzzy/open_browser/open_search_prompt 各自手搓互斥与 return_state 捕获）、
  守卫型面板行（output/terminal/list/focus 的 null-guard lambda，~20 行同形状）、
  mx/fuzzy/browser 的 selected 循环（列表选择数学，三份）。
- **D5b**：搜索状态簇（~30 成员）收敛为 Search_session；匹配双源合一。
- **D6 主体**：七个 LSP 请求的 cancel/issue/clear 块 → Request_slot；代际计数器
  与 Lsp_stamp 之外的第三套机制已部分收口（见 a2dfde5）。
- **D7 全管线**：draw 编排化（当前 ~1,180 行）。
- **D9 私有化**：使用矩阵已建成（99 公共声明；25 仅内部使用）；推迟到 D5/D6
  整体迁移时收编（过早私有化在 app.h 结构手术中两次误伤，见任务队列）。

## 验证配方

每里程碑三车道：默认 `xmake build -y --all && xmake test -y`（41 套件）；
ASan 车道（build-asan + tests/lsan.supp，动析构序的域双跑重套件）；macOS
（ssh muk@192.168.50.110，配方见记忆 otter-macos-local：tar **必须
--exclude=.xmake**、shim 自检、`-v`、远端 `< /dev/null`、分步退出码）。
