# 阶段 18：Git 集成（完整规划）

状态：**已按包落地至 EXT23，EXT24 为收尾包**（K1–K10、V2a/V2b-1/V2b-2/V2c-1/
V2c-2、V3/V4/V5、L1–L6、EXT1–EXT23 已提交；EXT24 见 16.1）。逐包内容与延后项
见第十六节。
平台 I/O 前置已落地（`06bd967`…`a13e65f`：File_stat/stat_batch、File+Share、长路径、
atomic_write/rename、File_lock 共享模式、File_stat_cache、Io_executor、workspace 写锁）。

本文取代此前所有阶段 18 草案；决策来源标注在对应条目。

---

## 一、决策总表

| # | 决策 | 结论 |
|---|---|---|
| D1 | 后端 | git CLI 唯一，不引入 libgit2 |
| D2 | 执行模型 | 本地 lane（FIFO）+ 网络 lane 独立；worker 只写结果，主线程帧泵回收 |
| D3 | 上下文 | workspace 根 → `rev-parse --show-toplevel` 发现仓库根；命令 cwd/缓存键/worktree 操作绑仓库根；**整仓 status**；无仓库时 Git 面隐藏并降级 |
| D4 | 解析线程 | worker 上 "跑 git + 解析"；执行器提供 `submit_task`；强类型槽回传 |
| D5 | 状态模型 | 完整 porcelain v2：branch head/upstream/ahead-behind/detached、X/Y 枚举、orig_path、unmerged 集合；不请求 ignored |
| D6 | 刷新 | `.git` 关键路径事件**即时置脏**（无 500ms 去抖；树刷新与文档 tab 重载保留 150 ms 去抖，以 16.1 K3 的即时置脏为准）；按需 `ensure_fresh()`；脏或 TTL 5s 才跑；面板隐藏时不做**面板专用**轮询（状态轮询照常，见第九节门禁 3 与第十节） |
| D7 | Untracked | `-u<mode>`（默认 `normal`：目录一行；`all` 逐文件），由 `status.untracked` 配置选择 |
| D8 | 状态栏 | 右侧贴 tab 段：`main ↑2 ↓1`；detached `HEAD@sha`；merge/rebase 追加状态词；**linked worktree 追加 `wt:<name>`**；无仓库整段隐藏 |
| D9 | 树标记 | App 持有标记表（规范化路径→字母 + 目录聚合），File_tree_view 标记回调；Tree 模型保持纯 |
| D10 | Lua/C++ 分界 | 薄内核六件（进程/lane、发现、解析、缓存、异步桥、渲染原语）+ Lua 编排 |
| D11 | 数据契约 | `otter.git.status()` 快照 + `on_git_status` 钩子 + `run_async(args, cb)`；无同步 run |
| D12 | Lua 懒加载 | 单个内建懒插件 `git.lua`；触发 `on_git_repo` / `cmd git` / `keys <leader>g`；内部按需 require |
| D13 | 只读实例 | 第二实例（workspace 写锁被占）的 Git 写操作在**内核/App 层**全部拒绝并提示：覆盖所有 App 传输（原始 argv 写、shell、typed 写、交互式提交、merge 视图的冲突暂存 `git add`）；插件 `writable()` 只是前置守卫。原始 argv 读由 `argv_is_read_only` 按**保守**白名单放行（只认列表/查询形状；branch/tag/remote/stash/worktree 仅列表形式；禁 `--output`；子命令前禁 `--`；各子命令有位置参数上限；`symbolic-ref` 只允许读取形式），部分冷门读会被用户脚本拒绝；shell 行一律拒绝；读/快照仍可用 |
| D14 | Custom Commands | 核心功能，Lua 定义，kernel shell 模式执行，超时生效 |
| D15 | Undo/Redo | 基于 reflog，Lua 栈；默认 `reset --soft`，`--hard` 二次确认 |
| D16 | Worktree | kernel 管理 CRUD/状态；与 Workspace 一对一联动 |
| D17 | 交互式场景 | 临时 `GIT_EDITOR` 进程 + IPC；10 分钟超时 |
| D18 | 不做 | 见第十三节 |

---

## 二、分层

```text
Lua（builtin/plugins/git.lua + 子模块）
  命令/键位/右键菜单、smart checkout/merge、Custom Commands、
  Undo/Redo 栈、面板配置、diff 颜色、钩子订阅
        │  run_async / status() / on_git_* 钩子
C++ kernel（src/git/）
  Client（发现、generation、路由、槽）
  Status 解析器 | Log/Diff/Merge 解析 | PatchParser
  StateCache（TTL+watcher） | WorktreeManager | GIT_EDITOR 桥
  Executor（local/network lane）  ← 已存在
        │
git CLI（外部进程）
```

原生视图（C++，消费者）：
状态栏段、文件树标记列、Git Panel（Widget_kind::git）、Diff 视图、Merge 视图。

---

## 三、C++ 内核

### G-K1 Client 核心与平台缺口

- 执行器补 `submit_task(Lane, std::function<void(stop_token)>)`；`Finished` 保持 argv 任务的
  结果形状，任务自行写所属槽。
- `process::Spawn_options` 增加 `env`（POSIX setenv 于 fork 前、Windows 环境块）；git 一律注入：
  - `GIT_TERMINAL_PROMPT=0`（禁终端凭据提示）
  - `GIT_OPTIONAL_LOCKS=0`（读操作不抢 index.lock）
  - argv runner 另加 `LC_ALL=C` / `LANG=C`，让"不是仓库"之类的失败分类在本地化系统上
    仍然可辨认（调用方覆盖优先）。
  - shell 路径（`run_shell`，Custom Commands）同样注入 `GIT_TERMINAL_PROMPT=0` 与
    `GIT_OPTIONAL_LOCKS=0`——shell 里跑的 git 一样会卡在凭据提示直到 120s 网络超时，
    一样会为只读查询抢 index.lock；locale 两个变量**不**注入，用户命令自己的输出
    可以用用户的 locale。
- `git::Client`（App 成员，自持 Executor；析构先 join）：
  - `discover(root)`：`rev-parse --show-toplevel` + `--absolute-git-dir`；
    `.git` 为文件时解析 `gitdir:` 指针（worktree）。
  - `generation_`：workspace 切换/重新发现时递增；任务捕获代际，安装前比对，过期结果丢弃。
  - `poll()`：主线程取回已完成任务并派发（安装模型 / 调 Lua 回调）。
  - `cancel(id)`、`shutdown()`。
- 超时（全局强制）：status 10s，本地写/读 30s，worktree 10s，网络 120s，GIT_EDITOR 10min。

### G-K2 Status 模型与解析（纯函数）

```cpp
enum class Change : uint8_t { none, modified, added, deleted, renamed, copied,
                              type_changed, untracked, ignored, unmerged };
struct File_status {
  std::string path;      // 相对仓库根
  std::string orig_path; // renamed/copied
  Change index = Change::none;
  Change worktree = Change::none;
  bool unmerged = false;
  char raw_x = ' ', raw_y = ' '; // 保留原字母供诊断
};
struct Branch_status {
  std::string head;      // 分支名；detached 时为空
  bool detached = false;
  std::string oid;       // 完整 oid
  std::string upstream;
  int ahead = 0, behind = 0;
  bool merging = false, rebasing = false, cherry_picking = false,
       reverting = false;
};
struct Repo_status { Branch_status branch; std::vector<File_status> files; };
```

- 命令：`git status --porcelain=v2 -z --branch -u<mode>`（`<mode>` 来自
  `status.untracked`，默认 `normal`；merge 冲突读取固定 `-unormal`）。
- `parse_status(string_view) -> Result<Repo_status>`：`-z` NUL 记录；`#` 头解析；`1`/`2`/`u`/`?`
  行；路径不做编码转换（UTF-8 原样）；解析失败保留上一条成功状态并记日志。
- 夹具测试覆盖：重命名/复制、冲突七态、ahead-behind、detached、无上游、空仓库、非法输入。

### G-K3 StateCache 与失效

| 缓存项 | 键 | TTL | 失效信号 |
|---|---|---|---|
| Repo_status | 仓库根 | 5s | `.git/index`、`HEAD` |
| Branch_list | 仓库根 | 30s | `refs/heads`、`refs/remotes` |
| Remote_list | 仓库根 | 30s | `.git/config` |
| Log_page | (根, offset, limit) | 60s | 新提交/checkout/reset（写操作后全清） |
| Commit_detail | (根, oid) | 60s | 不失效（oid 不可变） |
| Stash_list | 仓库根 | 10s | `logs/refs/stash` |
| Tag_list | 仓库根 | 30s | `refs/tags` |
| Worktree_list | 仓库根 | 5s | `.git/worktrees` |

- 缓存命中零 subprocess；`ensure_fresh(需要者)` 在脏或过期时提交一次读取任务，
  同项在途任务去重（按缓存项 key）。
- watcher 用 `file::File_watcher`（watch_file/watch_dir）；`.git` 事件即时置脏（不去抖）。
- 写操作完成后主动失效相关项；`checkout`/`reset`/`merge` 全清。

### G-K4 Log 与提交详情

- `git log --format="%H%x00%h%x00%an%x00%ae%x00%at%x00%s" -z -n <limit> --skip <offset>`；
  默认 100/页，最近 500 条 LRU。
- `git show <oid> --no-color -U3` 提交详情；文件列表来自 `git show --name-status -z`。

### G-K5 Diff 与 PatchParser

| 范围 | 命令 |
|---|---|
| 工作区 vs 暂存区 | `git diff --no-color -U3 -- <path>` |
| 暂存区 vs HEAD | `git diff --cached --no-color -U3 -- <path>` |
| 工作区 vs HEAD | `git diff HEAD --no-color -U3 -- <path>` |
| 提交间 | `git diff <c1> <c2> --no-color -U3 -- <path>` |
| 未保存 Buffer | 快照写 cache 临时文件 → `git diff --no-index --no-color` |

- `PatchParser`（独立模块，纯函数）：
  `parse(unified_diff) -> File_diff{hunks{old_start,new_start,lines{kind,text}}}`；
  `build_stage_patch(File_diff, hunk, line_range) -> string`（`--unidiff-zero` 兼容）。
- 单行 stage：patch 写唯一临时文件 → `git apply --cached --unidiff-zero -- <tmp>`
  （进程层没有 stdin 半关闭，临时文件避免挂起；同理 unstage 用 `-R`）。
- diff 输出形态固定：`-c core.quotePath=false`（UTF-8 路径原样，不 C 引号化）、
  `--no-ext-diff --no-textconv`、`--src-prefix=a/ --dst-prefix=b/`（不受用户
  `diff.noprefix`/`mnemonicPrefix` 配置影响）。

### G-K6 Merge 数据

- 冲突检测：status v2 `u` 行 + `git rev-parse -q --verify MERGE_HEAD`。
- 三方内容：`git show :1:<path>`（base）、`:2:`（ours）、`:3:`（theirs）。
- `Merge_state{ bool in_merge; std::string merge_head; vector<Conflict_file> }`。

### G-K7 Branch / Remote / Stash / Tag

| 操作 | 命令 |
|---|---|
| 分支列表 | `git branch -a --sort=refname --format="%(refname)%00%(refname:short)%00%(HEAD)%00%(upstream:short)%00%(objectname)"`（跳过非 `refs/heads\|refs/remotes` 的 detached 伪行与 `refs/remotes/*/HEAD` 符号引用；`%(objectname)` 是分支尖端的全 oid，EXT16 起随行 id 与 `panel_selection` 一起给出） |
| 切换 / 创建 / 删除 / 重命名 | `checkout <b>` / `checkout -b <b>` / `branch -d|-D <b>` / `branch -m <old> <new>` |
| Rebase / Cherry-pick / Revert | 对应命令（本地 lane；冲突后自动打开第一个可打开的冲突文件，见 16.2） |
| Remote 列表 / 增删 | `remote -v` / `remote add|remove` |
| Fetch / Pull / Push | 对应命令（网络 lane） |
| Stash 列表 / push / pop / apply / drop | `stash list|push -u -m|pop|apply|drop` |
| Stash 详情 | `git stash show -p <stash>`（开只读的原始 patch 缓冲，不进 Diff 视图） |
| Tag 列表 | `git tag --list --sort=refname --format="%(refname:short)%00%(objectname:short)"` |

写操作一律：只读实例拒绝 → 执行前失效对应缓存 → 成功后发 `on_git_operation` 钩子。

### G-K8 WorktreeManager

```cpp
struct Worktree_info {
  std::string path, branch, commit_hash, lock_reason;
  bool is_main, is_current, is_dirty, has_unpushed, is_locked;
};
```

- 列表：`git worktree list --porcelain`；跳过 bare；`is_main`＝主仓库路径；
  rebase 中分支名从 `<gitdir>/rebase-merge/head-name` 恢复；
  dirty＝`status --porcelain` 非空；has_unpushed＝`log <branch>@{u}..<branch>` 非空
  （rebase 中 HEAD 分离，裸 `@{u}..` 会失败）。
- 操作：`worktree add|add -b|add --detach|remove|lock|unlock|move|repair|prune`。
- 安全约束：
  - 禁止嵌套在主项目目录内；默认预填 `<repo 父目录>/<repo 名>-worktrees/<repo 名>`（git 会自动创建缺失的父目录）；
  - 同一分支不能双检出（添加前检查 `git worktree list`）；
  - remove 前：locked 先要求解锁；dirty 或 has_unpushed 二次确认；
  - 只读实例拒绝一切写操作。

### G-K9 Lua 桥与钩子

- `otter.git.run_async(args, cb)` / `run_shell_async(line, cb)` / `cancel(id)`；
  回调在主线程帧泵执行，参数 `{code,out,err,timed_out,cancelled}`；
  workspace 切换后旧回调收到 `cancelled:true` 且不再触碰 UI。
- `otter.git.status()`：返回缓存快照表（见第七节），调用即 `ensure_fresh`。
- 新钩子：`on_git_repo`（发现仓库/切换根）、`on_git_status`（每次安装）、
  `on_git_operation`（写操作成功，带操作名与影响路径）、`on_git_conflict`（进入合并）。
- 任务队列监控：`Client::queued(Lane)` 直接读执行器的队列深度；`poll()` 里两条 lane
  分别与阈值比较，任一达到 ≥ 16 就记一条 warning。5 s 限频：两条 lane 共用同一个
  时间戳（一次告警压住两条 lane），它和发现失败日志各有一个时间戳，互不吞并；
  不阻塞、不弹窗——纯日志信号。

### G-K10 交互式 GIT_EDITOR

- 每次调用创建临时目录：模板文件 `message.txt`、完成标记 `done`、退出码 `exit`。
- `GIT_EDITOR=<helper>`（POSIX sh / Windows .cmd）：
  1. 复制 `$1` → `message.txt`；
  2. 写 `request` 标记（含调用序号）；
  3. 阻塞等待 `done`（轮询 100ms，上限 10min，超时 exit 1）；
  4. 复制 `message.txt` → `$1`，exit 0。
- Otter 侧（App 帧泵 `service_git_editor()`）：看到 request 就把
  `<dir>/message.txt` 开成可编辑的普通 tab（标题「Git commit message」）。
  在这个 tab 上保存并关页 → 写 `done`（带 `message.txt` 文本），git 继续提交；
  未保存直接关闭 → 写 `exit 1`，回调 `cancelled`；git 自身超时 → 回调
  `timed_out`；workspace 切换 → 未应答的 session（还没写 done/exit）在 helper
  写出 `request` 后补 `exit 1` 并回调 `cancelled`（提交结果已在途的 accepting
  阶段不再写拒绝标记）。App 退出
  （shutdown）不回调：内核把 editor 任务按 cancelled 收口，进程退出后自然停止；
  残留 session 目录由下次启动的清扫处理。`message.txt` tab 走普通保存路径（不挂
  watcher、不进最近文件/会话文件/最近关闭列表，也不被 smart checkout 的编辑锁
  冻结）：`mark_saved` 记录保存点，所以保存后再编辑、再 undo 回保存点即视为
  已保存，关页会接受；只有越过保存点的编辑（或未在快照 revision 保存就关页）
  才取消。
  强制关闭走 `teardown_tab`（不弹脏卡），tab 上还有 cut/save 在跑时顺延到下一帧。
- 入口：Lua 绑定 `otter.git.commit_editor(cb)` 与命令 `git_commit_editor`
  （`<leader>g C`）；`git_commit` 的 prompt + `-m` 路径保持不变。
- git 进程本身由执行器管理（10min 超时兜底，kill 进程树）。

---

## 四、原生视图

### G-V1 状态栏段 + 文件树标记（首刀）

- 状态栏：右侧贴 tab 段（D8）；merge/rebase 词来自 Branch_status 检测
  （`MERGE_HEAD`、`rebase-merge/` 目录）；linked worktree（仓库根 != 主 worktree 路径）
  追加 `wt:<name>`，主 worktree 不显示。
- 文件树：App 的 `Git_marks` 表（`normalized path -> char`，目录聚合规则：
  conflict > modified > added/deleted > untracked）；`File_tree_view` 增加
  `set_marks(const Git_marks*)`，行内图标后固定列绘制；**子树有修改的目录行同时用
  修改色着色**；无 Lua 环境同样工作。
- 未跟踪目录行（以 `/` 结尾）标记该目录节点。

### G-V2 Git Panel

- 新 `Widget_kind::git`；Panel 内自带七标签：Status / Branches / Tags / Remotes /
  History / Stash / Worktrees；默认左侧、默认 Status；标签切换不并列。
- Status 子面板：Staged / Unstaged / Conflicts 分组；行 = XY 字母 + 路径；
  点击开 diff；右键（菜单来自 Lua `otter.git.menu`，共七行）Stage / Unstage /
  Discard / Open diff / Stage all / Unstage all / Commit…（后三行为整树动作；
  键位保留，没有顶部按钮行）。
- Branches/Tags/Remotes/History/Stash/Worktrees：列表 + 底部动作条（动作全部走 Lua 命令）。
  - Branches：点击看最新提交；双击 smart checkout；右键 Checkout / Merge /
    Abort merge。
  - History：点击提交详情（文件列表 + diff）；右键 Open commit / Copy hash /
    Revert commit / Abort revert / Cherry-pick commit / Abort cherry-pick
    （复制走 `otter.clipboard.set`）。
  - Stash：View Diff 进 Diff 视图；Pop/Apply 冲突都会经 `on_git_conflict`
    自动打开第一个可打开的冲突文件（冲突缓冲内标记着色，见 16.2）。
    Apply 恒保留条目（冲突与否都不 drop）；Pop 冲突时条目也保留（只有干净
    pop 才丢弃）。Pop/Apply 的普通失败（如 untracked 碰撞，已应用的 tracked
    部分不标记冲突）同样先刷新状态快照再报错。
  - Worktrees：双击/[switch] 切 Workspace；右键 Add worktree… / Remove / Lock /
    Unlock / Move… / Repair… / Prune stale。
- 冲突时面板折叠到最小宽度；冲突清零后恢复；可拖分割线。
- Lua 配置 `otter.git.panel`：position（left/right/bottom）、tab_order、
  default_tab、tabs_enabled 与 collapse_on_conflict（见 16.2）。
- 行数据来自 K3 缓存快照；面板不自己跑 git。

### G-V3 Diff 视图

- `PaneLayout Split(row)`：左旧右新，行对齐；两侧只读 Buffer。
- **新增原生能力**：
  - `Editor` 只读闩锁（编辑被拒、保存被拒；搜索/复制/滚动可用）；
  - `open_buffer_text(name, text, read_only)` seam（`git show` 内容直接进文档，Heap 叶节点）；
  - `Viewport_group` 同步滚动（按行锚点映射，不是像素对齐）。
- 不支持编辑；支持搜索、滚动、复制。

### G-V4 Merge 视图

- 结果缓冲可编辑；冲突标记（`<<<<<<<`/`=======`/`>>>>>>>`）经 PropertyTree 着色。
- Accept Ours / Theirs / Both 命令：替换冲突区文本（一次 undo 组）。
- 可选三方并排：`Split(row, 0.33)` base/ours/theirs + 底部结果（后续增量）。
- 完成：`git add` + Lua 驱动 commit；发 `on_git_conflict` 解除事件。

### G-V5 Worktree × Workspace

- 创建 worktree：**没有独立的 workspace 注册表**——session 文件就是注册表（phase 14 的
  workspace 会话持久化）；`C-x C-p` 切 workspace 走的是同一个目录浏览器（Ctrl-Enter
  确认），不是从注册表里挑。新 worktree 建好不自动切走。
- 切换：`set_workspace` + 重新发现仓库 + generation 递增 + 会话切换（既有语义）。
- 同一 `.git` 的多个窗口：各自 workspace 写锁按 root 独立；worktree 之间互不阻塞。

---

## 五、Lua 层

```text
builtin/plugins/git.lua          唯一入口（lazy）
  git/config.lua                 默认配置 + 合并 otter.git.config
  git/status.lua                 on_git_status 订阅、状态栏增强、树标记操作
  git/commands.lua               :git 命令族、键位、右键菜单注册
  git/smart.lua                  smart_checkout / smart_merge（回调状态机）
  git/custom.lua                 Custom Commands
  git/undo.lua                   reflog Undo/Redo 栈
```

### G-L1 骨架与懒加载

- `git.lua` 插件清单（任一 trigger 即懒加载）：`on = {"on_git_repo"}`，
  `cmd = {"git", "git_files"}`，`keys = {"<leader>g"}`；首个触发载入。L1 为
  单文件（loader 暂无插件内 require 机制，子模块拆分待机制落地）。
- 注册：`:git <subcommand>` 命令族（status/branch/checkout/commit/stash/worktree/…）；
  `<leader>g` 键位表在 `git.lua` 里用 `otter.keymap.bind` 注册（`default_keymap.lua`
  与 C++ 兜底里都没有这张表，不存在"三处一致"）。
- 非仓库 workspace：永不加载（App 测试钉住）。
- `OTTER_NO_PLUGIN`：内核 UI（状态栏段、树标记）仍可用；Lua 动作面缺席。

### G-L2 状态动作

- Stage / Unstage / Discard / Stage All / Unstage All / Commit：
  Lua → `run_async`；成功后等待 `on_git_status` 新快照刷新面板与树。
  Stage All / Unstage All / Commit 除键位外也在 Status 右键菜单里（后三行，
  标记为 row-agnostic，见 EXT25），键位不变。
- Commit 消息：`git_commit` 仍是 prompt + `-m`；`git_commit_editor`
  （`<leader>g C`）走交互式 `GIT_EDITOR`，在「Git commit message」tab 里编辑、
  保存并关页即提交，未保存关闭/超时即取消（回调 `cancelled`）。两条路径共享
  `with_undo("commit", ...)`。
- 所有写动作先检查只读实例（D13）。

### G-L3 智能迁出 / 智能合并

`smart_checkout(target)`：
1. `otter.git.would_overwrite(target, "checkout", cb)` 回调的 `code` 0/1/2 即 clean / would_overwrite / worktree_elsewhere；
2. clean → `checkout`；
3. would_overwrite → 确认 → `save_all_dirty_buffers` → 编辑锁 →
   `stash push -u -m "otter-smart-checkout"` → `checkout` → 成功 `stash pop`，
   失败 `stash pop` 恢复并报错；
4. `stash pop` 冲突 → 自动打开第一个可打开的冲突文件（见 16.2）；
5. 目标分支已在其他 worktree 检出 → 建议切到该 worktree（不硬切）。

`smart_merge(source)` 同构；merge 自身冲突时不 pop stash，直接自动打开第一个
可打开的冲突文件（见 16.2）。

探针就是内核的 `would_overwrite(branch, op)`（Lua 绑定同名，回调读 `code` 与 `out`）：
内核侧 `evaluate_overwrite` 是一张纯真值表（status 快照 + 目标触及路径 + 目标跟踪
路径 + worktree 列表），不跑 `git merge-tree`、也不跑 `git diff --quiet <branch>`。
`code` 为 0 clean / 1 would_overwrite（`out` 是 NUL 分隔的重叠路径）/ 2
worktree_elsewhere（`out` 是该 worktree 路径）；其它值都是失败，带 git 的 stderr。

### G-L4 Custom Commands

```lua
otter.git.custom_commands = {
  { name = "Push with lease", command = "git push --force-with-lease",
    context = {"branch"}, confirm = true },
  { name = "Open in GitHub", command = "gh browse {{file}}", context = {"file","line"} },
}
```

- 上下文变量：`{{file}} {{line}} {{branch}} {{commit}} {{repo_root}} {{worktree_path}}`
  ——替换发生在内核侧（绑定层的 `substitute_git_context` 先按快照填值，再交给 shell），
  Lua 不做字符串替换；
- 执行走 shell 模式（`run_shell_async`），超时生效；`confirm=true` 先弹确认卡；
- 输出进消息中心/output 面板（用户可选）。

### G-L5 Undo / Redo

- `execute_with_undo(fn)`：写操作前记录 `{head, branch}`，成功后压栈；
- `undo()` → `reset --soft <before>`（可配置 hard；hard 前二次确认，提示未提交修改丢失）；
- 只撤销本会话内由 Otter 发起的操作；命令行外部操作不入栈；
- worktree 操作入栈（`add` 的逆是 `remove`）；
- 栈深上限 100，超出丢最旧。

### G-L6 完整 API 与配置

```lua
otter.git.status() -> table            otter.git.refresh_status()
otter.git.diff(range, path)            otter.git.log(limit, offset)
otter.git.show(commit, path)           otter.git.stage(paths) / unstage(paths) / add(paths)   -- add = stage 别名
otter.git.commit(message)              otter.git.merge(branch)
otter.git.rebase(branch)               -- 未绑定内核；rebase / revert / cherry-pick 走插件命令
otter.git.stash_push(message) / stash_pop() / stash_apply() / stash_drop()
otter.git.branch_list() / branch_create() / branch_delete()
otter.git.remote_list() / remote_add() / remote_remove()
otter.git.tag_list()
otter.git.would_overwrite(branch, op, cb)  -- 非阻塞探针；回调 code 0/1/2
otter.git.worktree_list() / worktree_add(path, branch, opts) / worktree_remove(path)
otter.git.worktree_lock(path) / worktree_unlock(path) / worktree_move(from, to, cb) / worktree_repair(path, cb) / worktree_prune()
otter.git.run_async(args, cb) / run_shell_async(line, cb) / cancel(id)
otter.git.run(line, context)           -- = run_shell_async + {{var}} 替换（原 API 名）
otter.git.smart_checkout(branch) / smart_merge(branch)
otter.git.undo() / redo() / execute_with_undo(fn)
```

配置（`otter.git.config`）：
`panel{}`、`diff.colors{}`、`status.ttl_ms`、`status.untracked = "normal"|"all"`、
`history.all`（见 EXT8）、`timeouts{status,local,worktree,network}`、
`custom_commands{}`、`smart.stash_prefix`、`undo.mode = "soft"|"hard"`、
`commit.template`。

钩子：`on_git_repo`、`on_git_status`、`on_git_operation`、`on_git_conflict`。

---

## 六、事件与数据流

```text
watcher(.git/*) ──即时置脏──▶ cache.dirty
面板可见 / 树要标记 / Lua status() ──ensure_fresh──▶ lane.submit(status job)
                                                        │ worker: git status + parse
帧泵 poll ◀── 完成槽 ◀─────────────────────────────────┘
   ├─ 安装 Repo_status → 发 on_git_status
   ├─ 状态栏段重画、树标记表重建
   └─ Lua 回调派发（run_async）
```

写操作流：Lua action → 只读检查 → lane.submit → 成功 → 失效相关缓存 →
`on_git_operation` → `ensure_fresh` → 新快照。

**写操作与打开缓冲**：git 写操作（checkout/reset/merge/stash pop…）可能一次重写大量文件，
事件速率会超过 watcher 的逐条处理。所以 stale 检测不再只依赖 watcher：每次状态轮询**真正
安装**新快照（`install_seq` 前进；内容相同的 TTL 轮询不触发）后，App 对**所有有基线的
打开 tab**做一次轻量 stat 比对——mtime/size 对上 tab 打开/保存时记录的 `loaded_stat`
（跟随符号链接，比对目标文件；`forget_path` 清除基线，GIT_EDITOR 的 `message.txt` 等
无基线 tab 跳过）。发现被改写时先刷新 `loaded_stat`（同一磁盘状态不会在下一次无关安装
重复提示），再按 watcher 的既有策略处理：**活动且可立即解析**的 tab 只挂
`external_change`，由同一 service tick 的 `resolve_external_change` 决定——干净缓冲照旧
静默重载（与 watcher 路径一致），脏缓冲由 announce 只提示一次；**后台 tab 或解析被阻塞的
活动 tab**（编辑任务、流式编辑、git 编辑锁）则当场 post 一次 `file changed on disk`。
这条复查路径本身绝不重载，脏缓冲保留自己的字节，解析仍由既有 resolve 流程接管。
已知边界：门禁是“真实安装”，若改写后的 porcelain 状态不变（例如已是 ` M` 的文件再次
被改写）就不会有新安装——打开文档的 watcher 路径负责这种情况，复查只是真实安装时的兜底。
stat 失败（文件消失）不挂闩：删除仍归 watcher。

---

## 七、Lua 快照表形状

```lua
{
  branch = { head="main", detached=false, oid="…", upstream="origin/main",
             ahead=2, behind=1, merging=false, rebasing=false,
             cherry_picking=false, reverting=false },
  files = {
    { path="src/a.cpp", index=" ", worktree="M", unmerged=false },
    { path="src/b.cpp", index="M", worktree=" ", unmerged=false },
    -- rename: path is the NEW path, orig_path the OLD one (git's order)
    { path="new.txt", index="R", worktree=" ", orig_path="old.txt" },
  },
}
```

`status()` 返回深拷贝快照（Lua 可安全持有；不暴露内部指针）。模型层保留 porcelain 原始
字母（未变更侧为 `.`）；快照表把 `none` 映射为空格 `" "`，Lua 侧无需再判断。

---

## 八、工作包与提交顺序

每包：先钉（红）→ 实现（绿）→ 该套件 + 受影响套件 → ASan（涉及线程的包）。

| 包 | 内容 | 依赖 | 测试 |
|---|---|---|---|
| G-K1 | `submit_task`、env 注入、Client（发现/generation/poll/cancel） | 已落基座 | test_git（Client 集成，真 git 临时仓库） |
| G-K2 | porcelain v2 模型 + 解析器 | — | 纯函数夹具（重命名/冲突/ab/detached/非法） |
| G-K3 | StateCache + watcher/TTL/ensure_fresh/去重 | K1/K2 | 缓存命中与失效、事件即时置脏 |
| G-K4 | Log + 提交详情 + LRU | K1/K3 | 分页/缓存 |
| G-K5 | Diff 四范围 + PatchParser + 单行 stage | K1/K2 | 解析边界、stage patch 回放 |
| G-K6 | Merge 数据 + 冲突检测 | K2/K5 | 三方内容、u 行 |
| G-K7 | Branch/Remote/Stash/Tag + 写操作 | K1/K3 | 列表解析、只读拒绝 |
| G-K8 | WorktreeManager | K1/K3 | porcelain 解析、rebase 恢复、安全约束 |
| G-K9 | Lua 桥（run_async/cancel/status/hooks） | K1/K2/K3 | Lua 回调主线程、generation 丢弃 |
| G-K10 | GIT_EDITOR 桥 | K1 | 超时、取消、Windows shim |
| G-V1 | 状态栏段 + 树标记 | K2/K3/K9 | App 测试 + 无插件用例 |
| G-V2 | Git Panel Widget | K3/K4/K7/K8 | 视图单测 + 动作路由 |
| G-V3 | Diff 视图 + 只读 Buffer + 同步滚动 | K5 | 只读契约、锚点滚动 |
| G-V4 | Merge 视图 + Accept | K6/V3 | Accept 文本、undo 组 |
| G-V5 | Worktree × Workspace | K8 | 注册/切换/锁 |
| G-L1 | 懒插件骨架 + 命令/键位 | K9/V1 | 懒加载触发矩阵、无插件降级 |
| G-L2 | 状态动作 | V2/L1 | Lua 动作集成 |
| G-L3 | smart checkout/merge | K9/L2 | 回调链夹具（本地仓库） |
| G-L4 | Custom Commands | K9/L1 | 上下文替换、确认、超时 |
| G-L5 | Undo/Redo | K9/L2 | 栈语义、hard 确认 |
| G-L6 | 完整 API/配置/菜单/文档 | 全部 | API 清单对照 |

首刀（本次）：**K1 → K2 → K3 → V1 → L1**（status 端到端可见 + 懒插件骨架）。

---

## 九、门禁（验收）

1. 所有 git 调用经 Executor，超时生效；无同步阻塞主线程的 git 调用。
2. Porcelain 解析器独立测试覆盖：重命名/复制、七种冲突态、ahead-behind、detached、
   空仓库、非法行、UTF-8 路径、`-z` 内嵌换行。
3. 缓存命中 <10ms；大仓库（1 万文件）失效后刷新 <2s；面板隐藏时不做**面板专用**轮询
   （面板的 ref 列表 TTL 不跑）；只要绑定了仓库，5s 状态轮询照常运行——状态栏分支段
   与文件树标记是它的消费者。
4. Diff 四范围 + 未保存 Buffer diff 正确；PatchParser 边界（无上下文、EOF、CRLF）。
5. Merge 三方数据正确；Accept 三动作文本正确且一次 undo 组。
6. Worktree 列表解析正确（rebase 分支名恢复、bare 跳过、dirty/locked）；
   创建/切换与 Workspace 联动正确；分支双检出与嵌套路径被拒。
7. Git Panel 七标签可用；冲突自动折叠/恢复；动作全部走 Lua。
8. smart checkout/merge：clean / would_overwrite / worktree_elsewhere 三态正确；
   worktree 场景建议切换而非强切。
9. Custom Commands 上下文注入正确、确认生效、超时可见。
10. Undo/Redo 只影响本会话；`--hard` 二次确认；worktree inverse 正确。
11. 文件树标记与状态栏段正确；无仓库隐藏；无 Lua（OTTER_NO_PLUGIN）下原生部分仍工作。
12. Lua 懒加载：非仓库零加载；`on_git_repo`/`:git`/`<leader>g` 三触发各自生效。
13. 只读实例（第二实例）拒绝 Git 写操作并提示；读/快照可用。
14. GIT_EDITOR：`git_commit_editor` 打开「Git commit message」tab；保存并关页后
    git 继续并提交，未保存关闭/超时/workspace 切换正确退出（回调
    `cancelled` / `timed_out`），该 tab 不进入最近关闭列表。
15. ASan 车道：K1/K3/K9/K10 涉及线程与进程，套件全绿。

---

## 十、性能目标

| 场景 | 目标 |
|---|---|
| 面板隐藏、无交互 | 不做面板专用轮询；绑定了仓库时 5s 状态轮询照常运行（状态栏分支段、文件树标记是消费者）；空闲 CPU 维持 ~0.4% |
| status 快照（缓存命中） | <1ms |
| status 刷新（1 万文件仓库） | <2s，worker 解析不占主线程 |
| 树标记重建 | <1ms（哈希表 + 目录聚合一次） |
| 面板可见滚动 | 不触发 git 调用 |
| Diff 打开（1 万行文件） | <300ms，解析在 worker |

---

## 十一、错误与降级

- git 不在 PATH / 非仓库 / 发现失败：Git 面整体隐藏，状态栏段消失，日志一条；不弹窗。
- 命令失败：`{code,err,out}` 经回调/消息中心呈现；解析失败保留上次成功状态。
- 只读实例：写操作返回拒绝 + 状态通知。
- watcher 不可用：缓存退化为纯 TTL（5s），仍按需刷新。
- 大仓库防爆：status `-u<mode>`（默认 `normal`；merge 冲突读取固定 `normal`），
  `all` 主动放弃这一防爆；log 分页；diff 按文件；输出捕获上限 8 MiB（已达）。
- 进程泄漏：Executor 析构 request_stop + 杀进程树（已达）；Client 析构时清扫**自己
  尚未收口**的 `GIT_EDITOR` 会话目录（`request_editor` 建好目录就登记，正常收口时
  撤销登记，析构函数兜底删掉仍登记着的目录；该成员声明在 Executor 之前，所以两条
  lane 先 join 完它才跑），启动时另外清扫超过阈值（11 分钟）的遗留 `git-edit-*`。

---

## 十二、风险与回滚

| 风险 | 缓解 / 回滚 |
|---|---|
| 只读 Buffer 契约破坏编辑路径 | 只读闩锁只拦 `apply_edits`/保存入口，测试钉住搜索/复制仍可用；问题即回滚到"diff 用临时文件只读打开" |
| 同步滚动体验差 | 按行锚点而非像素；烂则先不做同步（视图仍可用） |
| Git Panel 与 Lua 动作耦合 | 动作只经命令/`run_async`，Panel 不直接调 Lua 表 |
| worktree 切换破坏会话 | 走既有 set_workspace + 会话语义；worktree 只登记不自动切 |
| GIT_EDITOR 在 Windows 的 shim 兼容 | `.cmd` + 文件标记轮询（无命名管道依赖）；超时由执行器兜底 |
| 缓存与真实状态偏差 | watcher 事件 + TTL + 写操作主动失效；快照带代数，过期丢弃 |
| 第二实例语义被误解 | READ-ONLY 徽章常驻 + 写操作拒绝提示 |

---

## 十三、明确不做

- 不引入 libgit2；不实现 Git 协议。
- 不实现 SSH/HTTPS 认证（依赖 git 配置与 credential helper）。
- 不实现 patch apply（交给 `git apply`；仅生成 patch 文本）。
- 不做图形化 commit graph（History 为列表）。
- 不做 Git LFS 特殊处理；不做跨仓库操作。
- 不做 Lua 自定义绘制面板（渲染只有原生路径）。
- 不提供 Lua 同步 git 调用。
- 不做整个工作树的递归 watcher（`.git` 关键路径 + 按需刷新）。

---

## 十四、lazygit / git4idea 参考映射

| 能力 | 参考 | 落点 |
|---|---|---|
| 面板式 status + 暂存操作 | 两者 | K3 + V2 + L2 |
| per-line stage | lazygit | K5 PatchParser + L2 |
| 分支/远程/stash/worktree 面板 | 两者 | K7/K8 + V2 + L2 |
| 历史列表 + 提交详情 | git4idea | K4 + V2 |
| 三方冲突解决 | git4idea | K6 + V4 |
| Custom Commands（配置驱动） | lazygit `customCommands` | L4（Otter 用 Lua） |
| 提交消息编辑器 | 两者 | K10 + L1 |
| blame/annotate、PR 集成 | git4idea | 不在本轮（后置候选） |

---

## 十五、原阶段 18 工作包覆盖对照

| 原包 | 新编号 |
|---|---|
| 18-GIT-1 GitCommandExecutor | 已落地 `4b83d6c`（+K1 补 submit_task/env） |
| 18-GIT-2 PatchParser | K5 |
| 18-GIT-3 GitStateCache | K3 |
| 18-GIT-4 Status + Diff | K2/K3（status）/ K5（diff） |
| 18-GIT-5 Diff 视图 | V3 |
| 18-GIT-6 Log + 分页缓存 | K4 + V2(History) |
| 18-GIT-7 Merge 数据 + 视图 | K6 + V4 |
| 18-GIT-8 Branch/Remote/Stash/Tag | K7 + V2 |
| 18-GIT-9 WorktreeManager | K8 |
| 18-GIT-10 Worktree × Workspace | V5 |
| 18-GIT-11 Git Panel | V2 |
| 18-GIT-12 Lua 编排 | L1–L5（+K9/K10） |
| 18-GIT-13 文件管理器 + 状态栏 | V1 |
| 18-GIT-14 Lua API + 配置 | L6 |

无未覆盖项。

---

## 十六、实施状态（2026-12-10 收尾）

阶段 18 在 `feat/git-integration` 上按包闭环：每包红先测试 → 默认套件全绿 →
相关包 ASan 绿 → 双路评审后确认。以下记录实际落地内容、真实可用的 API 面，以及
明确延后的项。

### 16.1 已落地包

| 包 | 实际内容 |
|---|---|
| K1 | `git::Client`（发现、generation、poll、cancel）；双 lane 执行器 `submit_task`、固定 env 注入、status/本地/worktree/网络超时。 |
| K2 | porcelain v2 模型与解析（重命名/复制、七态冲突、ahead-behind、detached、UTF-8、`-z` 内嵌换行）；解析失败保留上一条成功快照。 |
| K3 | `State_cache`：TTL、dirty、in-flight 去重、install_seq/events；`.git` 关键路径变化即时置脏，空闲 5s TTL 重取；写操作后主动失效。 |
| K4 | `Log_cache` 分页（默认 100/页）与 commit 详情只读缓冲。 |
| K5 | diff 四范围内核 + `PatchParser`（diff 视图见 V3）。 |
| K6 | merge 数据、冲突检测与三方内容读取（Merge 视图见 V4）。 |
| K7 | Branch/Remote/Stash/Tag 列表解析与 stash 写操作（Lua 动作见 V2b/V2c-2）。 |
| K8 | `WorktreeManager` 列表/remove/lock/unlock；remove 默认不 force，dirty/unpushed 由插件二次确认后 force。 |
| K9 | Lua 桥：`status`/`run_async`/`run_shell_async`/`cancel`/typed writes，及 `on_git_repo`/`on_git_status`。 |
| K10 | 交互式 `GIT_EDITOR` 桥（内核 + App tab 接入）：`service_git_editor()` 把 `message.txt` 开成可编辑 tab，保存并关页 → `complete(true, 文本)`；未保存关闭/超时/workspace 切换 → 拒绝或取消。Lua `otter.git.commit_editor(cb)` 与命令 `git_commit_editor`（`<leader>g C`）为入口；`git_commit` 的 prompt + `-m` 保留。 |
| V2a | Git Panel Widget：标签骨架、Status 分组/行、Status 右键七行（前四行为按行动作，后三行为整树批量动作）。 |
| V2b-1 | Branches/Remotes 两页；refs 列表按事件序列刷新、内容门控 install_seq。 |
| V2b-2 | History/Stash/Worktrees 列表：History 分页与提交详情、Stash 详情只读缓冲、失败/销毁代际守卫。 |
| V2c-1 | 声明式右键菜单 `otter.git.menu[tab]`（`<mouse-right>`；未知命令跳过、九行截断限频）。 |
| V2c-2 | Stash/Worktrees 动作：Pop/Apply/Drop、Remove/Lock/Unlock，六个 typed 绑定 + 确认卡 + 只读复检。 |
| V3 | Editor 只读闩锁与只读拆分 diff 视图（`otter.git.diff` 四范围）。 |
| V4 | Merge 视图与 Accept Ours/Theirs/Both、冲突标记着色；冲突后由内建插件自动打开第一个可打开的冲突文件（见 16.2）。 |
| V5 | Worktrees 行 Enter/双击经 `set_workspace` 切换（无独立 workspace 注册表，session 即注册表）。 |
| L1 | 单文件懒插件 `git.lua`（`on_git_repo` / `cmd git` / `keys <leader>g`），非仓库零加载。 |
| L2 | 状态动作：Stage/Unstage/Discard/Stage All/Unstage All/Commit（只读实例先拒绝）；Stage All / Unstage All / Commit 同时是 Status 右键菜单的后三行（键位保留，见 EXT25）；`git_commit_editor` 走 GIT_EDITOR tab。 |
| L3 | smart checkout/merge 状态机：探针三态、确认卡、save→lock→stash→op→pop、冲突留 stash、worktree-elsewhere 建议切 workspace。 |
| L4 | `otter.git.custom_commands`（live 读取、畸形跳过、九条上限、confirm 卡）+ `<leader>g X` picker + `{{token}}` 替换。 |
| L5 | 会话 undo/redo：最近 100 次 Otter 状态移动、soft/hard、外移拒绝、workspace 变更清栈。 |
| L6 | `otter.git.config` 配置表、`on_git_operation`/`on_git_conflict` 发射、`otter.git.set_status_ttl`、类型文档与本收尾节。 |
| EXT1 | Tags 页（Branches 之后，共七标签：Status / Branches / Tags / Remotes / History / Stash / Worktrees）与 tag/remote 写动作：Tags 懒加载与既有失效矩阵刷新、`request_tag_delete` 内核写入、四个 typed 绑定、prompt（Create tag… / Add remote…）与确认卡（Delete tag / Remove remote）、`otter.git.menu.tags` / `menu.remotes`、`on_git_operation` 发射。 |
| EXT2 | 冲突后自动打开第一个可打开的冲突文件：`on_git_conflict` 只置一次性闩锁，下一次 `on_git_status` 装上快照时扫 unmerged 行、打开第一个可打开的文件（两侧都删的 DD 行跳过；连续三次快照没有 unmerged 行就丢闩锁；repo/workspace 切换同样清闩锁）；开关是 `otter.git.config.conflict.auto_open`（缺省 true），策略全在内建 `git.lua` 里。 |
| EXT3 | Worktrees 页的 add / prune：typed `worktree_add(path, branch?, mode?, cb)` 与 `worktree_prune(cb)`、内建插件的添加流程与 Prune 菜单行（路径契约见 16.2，三模式与竞态回退见 EXT14）。 |
| EXT4 | 面板配置 `otter.git.panel`：`position`（left/right/bottom 的停靠重建）、`tab_order`（契约名排序，活动标签按 kind 保持）、`collapse_on_conflict`（unmerged 边沿压缩到 `kMinRatio` / 恢复原比例，拖拽让路）。 |
| EXT5 | status 的 untracked 模式：`otter.git.set_untracked_mode("normal"\|"all")` 与 `otter.git.config.status.untracked`（缺省 `normal`：未跟踪目录聚成一行 `dir/`；`all` 逐文件列出，由用户主动放弃这一防爆）。模式由内核 `Untracked_mode` 持有、提交时按值捕获；merge 冲突读取固定用 `normal`。 |
| EXT6 | 单提交 revert：History 右键 `Revert commit` 或 `<leader>g v` 跑 `git_revert_commit`（`git revert --no-edit <oid>`，ADD 历史不重写，无确认卡）；成功发 `on_git_operation {op="revert", target=7 位短 oid}` 并记 undo；冲突留 `REVERT_HEAD`、不记 undo，发 `on_git_conflict {op="revert", target=短 oid, out=原文}` 并按 16.2 自动打开首个冲突文件；`git_revert_abort`（History → Abort revert）跑 `git revert --abort`，不记 undo、不发 operation 钩子。`Branch_status.reverting` 由 `REVERT_HEAD` 填充。 |
| EXT7 | 单提交 cherry-pick：History 右键 `Cherry-pick commit` 或 `<leader>g p` 跑 `git_cherry_pick_commit`（`git cherry-pick <oid>`，复用原提交信息，ADD 历史不重写，无确认卡）；成功发 `on_git_operation {op="cherry_pick", target=7 位短 oid}` 并记 undo；冲突留 `CHERRY_PICK_HEAD`、不记 undo，发 `on_git_conflict {op="cherry_pick", target=短 oid, out=原文}` 并按 16.2 自动打开首个冲突文件；`git_cherry_pick_abort`（History → Abort cherry-pick）跑 `git cherry-pick --abort`，不记 undo、不发 operation 钩子。`Branch_status.cherry_picking` 由 `CHERRY_PICK_HEAD` 填充。配合 EXT8 的 `history.all`，History 可直接选取其它 ref 的提交做跨分支 pick。 |
| EXT8 | History 范围配置 `otter.git.config.history.all`（布尔，默认 false）与 `otter.git.set_history_all(all)`：true 时首页与翻页的 `git log` 都在 `"log"` 后插入 `HEAD --branches --remotes --tags`（当前 HEAD + 本地/远程分支与 tag；不含 reflog、stash、notes、replace、bisect WIP），不加 `--graph`/`--decorate`/`--topo-order`；false 维持 HEAD 祖先。行 id/subject 原样，所以跨分支行直接可做 EXT7 的 cherry-pick。 |
| EXT9 | Worktrees 页的 move / repair：typed `worktree_move(from, to, cb)`（两路径都按 `worktree_add` 的契约解析：相对路径落到仓库根的父目录、`~` 前缀直接拒绝；内核 pre-flight 在 git 之前拒绝"目标已是 worktree"与"当前 worktree"，见 EXT23；dirty worktree 可以移动）与 `worktree_repair(path, cb)`（手工搬动后重连管理数据）；内建插件加 Move… / Repair 菜单行与只读复检。 |
| EXT10 | merge abort：Branches 右键 `Abort merge` 或命令 `git_merge_abort`——先弹确认卡（标题 `Abort merge?`，正文 `Uncommitted conflict resolutions will be lost.`；卡内动作复检 `otter.git.read_only()`），确认后跑 `git merge --abort`；只读实例在卡之前即拒绝，成功刷新状态并提示 `Merge aborted`，不记 undo、不发 operation 钩子；没有进行中的 merge 时 git 报 128 原文透传，另有 `Entry '<path>' not uptodate. Cannot merge.` 的 128 情形（merge 保持进行中）。 |
| EXT11 | rebase onto 选中分支：Branches 右键 `Rebase onto…` 或 `<leader>g o` 把当前分支重放到选中行上（确认卡；脏树透传 git 原文；冲突留 rebase 进行中，收口走终端 `--continue` 或 `Abort rebase`）；`git_rebase_abort` / `<leader>g O` 取消进行中的 rebase。 |
| EXT12 | `commit.template` 的提示初始文本访问器 `App::prompt_text()`，用例 `git commit: the configured template seeds the message prompt` 钉住种子与取消后暂存不变。 |
| EXT13 | 评审修复：staged rename 的 Unstage/Discard 同时处理 `orig_path`（卡片动作内用 `otter.file.exists` 复检重建的旧路径，拒绝覆盖；C 行只 reset 目标；RD 不声称留盘）；stash pop/apply 统一 `has_conflict`，apply 补冲突分支与新 op `stash_apply`，普通失败也 refresh。 |
| EXT14 | 评审修复：`worktree_add` 支持 existing/new/detached 三模式（`rev-parse` 探测 + "a branch named" 竞态单次回退）；`worktree_remove` 支持 force，dirty/unpushed 首拒后弹二次确认卡，locked/prunable 不弹。 |
| EXT15 | 本地分支动作：Branches 右键菜单追加 Create branch… / Rename branch… / Delete branch（八行），`<leader>g b` 直达创建。三个 typed 绑定 `branch_create(name, cb)`（`git checkout -b`，创建并检出）、`branch_delete(name, force?, cb)`（`git branch -d`，force 为 `-D`）、`branch_rename(from, to, cb)`（`git branch -m -- from to`）。删除先弹单卡；失败文本含 "not fully merged" 时再弹「Delete branch <name> anyway?」卡，「Delete anyway」动作复检只读后以 force=true 重试一次，其它失败（当前分支 "checked out at" / "used by worktree"、被其它 worktree 使用等）只留原错误。成功发 `on_git_operation`，`op` 为 `branch_create` / `branch_delete` / `branch_rename`，`target` 为分支名（rename 取新名）。 |
| EXT16 | 两处 V2 交互补齐。① Branches 单击：单击分支行打开该分支最新提交的只读详情（与 History 同一 `open_commit_detail` 缓冲）；Enter 与双击仍走既有 smart checkout。`Branch_entry` 增 `oid`（`%(objectname)`），Branches 行的 `id` 与 `panel_selection` 的 `{tab, name, oid}` 都带全 oid。② History 右键新增 `Checkout`（第二槽，紧跟 Open commit）：`git_history_checkout` 对选中提交跑 `git checkout --detach <oid>`，成功发 `on_git_operation {op="checkout", target=7 位短 oid}` 并记一条 `checkout` undo（Undo 按记录的前态恢复原分支或原 detached head）。 |
| EXT17 | 面板配置补齐 `default_tab` 与 `tabs_enabled`。`default_tab` 只接受七个契约名之一，非法/缺失回 `"status"`；仅**首次显示**选中它（被禁用时先回 `status`（若启用）再回第一个启用项），后续 show 不重置用户已切换的标签。`tabs_enabled` 为契约名的 1-based 数组，未知项与重复项丢弃、保留首次出现；缺失/空/全非法视为全开（标签条永不为空），启用项保持 `tab_order` 顺序。配置禁用当前活动标签时，面板落到 `default_tab`（若启用）或第一个启用项；禁用项不会出现在标签条，next/prev 只在启用项间循环。PRD 草图的 `tabs.enabled` 在扁平表上即 `tabs_enabled`。 |
| EXT18 | 工作树 add/remove 入会话 undo 栈（不碰 HEAD）。成功的内建 `git_worktree_add` 记 `{kind="worktree_add", path=<命令原串>, branch=<分支；detached 为 "">, label="add worktree <path>"}`；内建 `git_worktree_remove` 记 `{kind="worktree_remove", path=<行路径>, branch=<行分支；"(detached)" 归一为 "">, label="remove worktree <path>"}`。Undo：add 的逆是 remove（先 force=false；内核报 "force required" 时弹「Remove worktree <path> anyway?」卡，Cancel 保留记录、Force 复检只读后以 force=true 重试）；remove 的逆是按同一路径重新 add（branch 非空走 existing，空走 detached）。Redo 重放原方向，remove 方向同样先 force=false 并复用强制卡。成功发 `on_git_operation {op="undo"|"redo", target=<worktree path>}` 并刷新状态；失败/取消保留记录。lock/unlock/move/repair/prune 不入栈；typed `otter.git.worktree_add/remove` 直调不入栈；undo/redo 自身不产生新记录。 |
| EXT19 | Status 面板对 worktree_vs_index 行自动改看「index vs 未保存 buffer」。命中条件：同路径的 tab 存在且 `modified()`，文档非流式且不超过 8 MiB（diff 侧上限），行不是 worktree 删除态；未命中时仍走原有磁盘 diff。命中时快照 `text_in_range(0, byte_length())`，内核 `request_index_blob`（`git show :<path>`，新 typed 读）取 index 字节，两处唯一临时文件写快照与 index 后跑 `git diff --no-index`，旧侧=index、新侧=buffer（行标签仍为 `a/<path> (index)` / `b/<path> (worktree)`）。index 读取/临时文件失败自动回退磁盘 diff；staged 行（index_vs_head）、untracked、commit range、missing/gone 行行为不变。buffer 快照带 64 位内容键：同键的活 pair 只重聚焦，不同键先关闭该路径旧 pair/在途 build 再建新 pair（不叠加窗格）。 |
| EXT20 | Fetch / Pull / Push：Remotes 右键追加 Fetch / Pull / Push（共五行，在九行上限内），`<leader>g F` / `L` / `S` 直达。三者都在内核 network lane（`k_network_timeout`，120 s）执行；runner 已集中注入 `GIT_TERMINAL_PROMPT=0`，缺凭据直接失败而不会卡在终端提示，Otter 不提供提示 UI。Fetch/Push 接受可选 remote（空 = git 默认；非空复用 `valid_name`，`-` 开头或控制字符以 id 0 的 failed 结果收口、不 spawn git）；git 面板聚焦时从 Remotes 选中行取 remote（右键卡与面板内的键位），面板隐藏/失焦或在编辑器里按键时用默认远程。Pull 固定 `git pull --no-edit`（no-edit 保证合并不打开编辑器）。成功分别发 `on_git_operation {op="fetch"|"pull"|"push", target=<remote；pull 为 "">}`、刷新状态并 post `Fetched` / `Pulled` / `Pushed`；失败 post git 的错误文本。Push 先弹确认卡：选中 remote 时标题「Push to <remote>?」、detail 指向该 remote；否则「Push the current branch?」并指向 upstream。Push 动作复检只读后提交。Pull 冲突（`has_conflict`）：发 `on_git_conflict {op="pull", target="", out=原文}`、刷新状态、由既有 hook 在下次 status 安装时打开首个冲突文件，并提示「Pull left conflicts — resolve them, then commit (merge) or continue the rebase in a terminal; or abort the operation from the Branches menu.」（`op="pull"` 不猜合并/变基：`pull.rebase` 由用户配置决定）。三者都不入 undo 栈。 |
| EXT21 | 面板 ref 列表 TTL：Branches / Tags / Remotes 30 s、Stash 10 s、Worktrees 5 s。成功安装时为各列表记一个 `*_loaded_at` 时间戳；可见列表由面板 tick 在 TTL 到期后重读，隐藏列表在下一次显示/激活时检查（列表未加载或已过期才发起重读；Status 与 History 保持各自的缓存/TTL，不在此表）。状态轮询 settle 不再 bump `events`（只有 watcher/写后 refresh 的真实 dirty 才算失效），所以 5 s 的状态刷新不会重置 ref 列表；安装或 `.git` 事件仍清 `*_loaded`，失效优先于未到期 TTL。TTL 触发的刷新在途时旧行继续绘制，不显示 "Loading…"。TTL 为内部常量，无 API / 配置面；测试缝可覆盖 TTL 并平移 ref 列表时钟（确定性过期/按类老化）。 |
| EXT22 | 交互式提交编辑器接入 App：新增 `otter.git.commit_editor(cb)` typed 绑定与命令 `git_commit_editor`（`<leader>g C`，无右键菜单行），`git_commit` 的 prompt + `-m` 路径保持不变。App 在 `service_git_jobs()` 之后跑 `service_git_editor()`：helper 写 `request` 后把 `<cache>/git-editor/git-edit-*/message.txt` 开成标题「Git commit message」的可编辑 tab（临时 tab，不挂 watcher、不进最近文件/会话/最近关闭列表，也不被 smart checkout 的编辑锁冻结）；保存到快照 revision 后再关页 → `complete(true, 文本)`；未保存关闭（脏卡选 Don't save）→ `complete(false)`，回调 `cancelled`；git 超时 → 强制关 tab，回调 `timed_out`。workspace 切换（cache generation 变化）先给 slot 置 `cancelled`（排队中的 network-lane 任务在 pre-run 检查处直接收口，不会 spawn git）：未应答的 session 每个 tick 检查 helper 是否已写 `request`，一旦出现就补 `complete(false)`（只写一次），回调 `cancelled`；结果已在途的 accepting 阶段不写拒绝标记，只等内核收口。session 不立即删除：先投递一次 `cancelled`，之后即使 worker 晚到地发布 request 也能被回答，等 `done` 再擦除且不二次投递。App 退出（shutdown）不投递回调，也不强关 tab——内核按 cancelled 收口，残留 session 目录由下次启动清扫。强制关闭走 `teardown_tab`，该 tab 的 cut/save 在跑时顺延到下一帧。tab→job 映射在写标记前擦除，session 在回调前擦除（workspace 切换的延迟 session 除外）；`cancel(id)` 不适用于这类任务。message.txt 走普通保存路径（`mark_saved` 记录保存点）：保存后再编辑、再 undo 回保存点算已保存，关页接受；只有越过保存点或未保存就关页才取消。 |
| EXT23 | 评审修复：`worktree move` 的内核 pre-flight 拒绝移动**当前** worktree（`is_current` 且规范化路径等于 `from`；仓库根落在某个 linked worktree 里也算），判定放在目标检查之前，不依赖 `git worktree list` 的报告顺序；git 自身仍会拒绝 main 与 locked worktree。另补两个测试缝 `unwatch_key_for_test` 与 `popup_front_body`。 |
| EXT24 | 收尾包。① shell lane（`run_shell`，Custom Commands）注入 `GIT_TERMINAL_PROMPT=0` 与 `GIT_OPTIONAL_LOCKS=0`——shell 里跑的 git 同样会卡在凭据提示、同样会为只读查询抢 index.lock；locale 两个变量只给 argv runner，调用方的 `LC_ALL`/`LANG` 原样保留。② 两处原始文本 diff 补齐完整形状：commit 详情 patch 加 `-c core.quotePath=false`，commit 详情与 `stash show` 都追加 `--src-prefix=a/ --dst-prefix=b/`（两者都是展示文本，不进 patch 解析器）。③ git 状态监视补 `<common>/config`（另加 `git_dir/config.worktree`：主 worktree 下它与 `<common>/config.worktree` 是同一文件，linked worktree 下是覆盖项，只在 `extensions.worktreeConfig` 打开时存在）、`<common>/worktrees` 及其一层子目录、`<common>/logs/refs`；MERGE_HEAD 与 rebase 目录**故意不监视**——它们在操作中频繁变动，会引发 status 风暴，要先有去抖才谈得上。worktree 的父目录与一层子目录只在绑定（和 refs 根重同步）时扫描：绑定之后新增的 worktree 由父目录事件宣布，它的 admin 子目录要到下次重绑或 refs 根重同步触发的重扫才被监视，期间 Worktrees 列表靠自己的 5 s TTL 兜底；绑定那一刻还没有任何 worktree 的仓库，直到下次重绑或 refs 根重同步都没有 worktrees 监视。④ 队列深度监控：`Client::queued(Lane)` 读执行器队列，`poll()` 里两条 lane 分别与阈值比较，任一 ≥ 16 记一条 warning（5 s 限频，两条 lane 共用一个时间戳、与发现失败日志各用各的；纯日志、不弹窗）。⑤ Client 析构清扫自己未收口的 editor 会话目录（`request_editor` 建目录即登记，收口时撤销登记，析构兜底删除）。 |
| EXT25 | Status 右键菜单在既有四行之后追加 Stage all / Unstage all / Commit…（追加不前置，共七行，仍在九行上限内；键位不变，不新增按钮行）。这三行在 `otter.git.menu` 里标记 `row_agnostic = true`（只认布尔 true，缺失或其它值按 false），`Git_menu_action` 携带该位；App 在选点时对这类行跳过 `git_row_identity` 复检，所以面板打开期间的 5 s 状态刷新把行重新分组后，它们不会再以「Git row changed」失败，但仍复检标签页、仓库绑定与命令存活：打开时捕获 `git_cache_->generation()`，选点时若绑定已变（workspace rebind）以「Workspace changed; reopen the menu」丢弃；generation 只在 bind / invalidate_status 时变化，5 s 状态安装不会触发。原有 Stage / Unstage / Discard / Open diff 四行保持行绑定，身份复检不变。 |
| EXT26 | 状态安装时的 stale 复查：每次状态轮询真正安装新快照（`install_seq` 前进）后，App 对**所有打开 tab** 做一次 stat 比对——不再只靠 watcher 事件，也不再只看活动 tab。每个 tab 在打开/缓冲交换（含 `adopt_external_content`，在读取**之前**取基线，读取竞态偏向提示）成功保存时记录 `loaded_stat`（mtime+size，**跟随符号链接**：读者拿到的是目标文件的字节）；`forget_path` 清除基线，GIT_EDITOR 的 `message.txt` 等无基线 tab 跳过。安装时对每个有路径且有基线的 tab 重新 stat，跳过保存在途、文件已消失（stat 失败不挂闩：删除归 watcher）和已挂闩（`external_change != none`，对后续 watcher 事件幂等）的 tab；mtime/size 不同即置 `external_change = modified` 并把 `loaded_stat` 刷新到本次 stat（同一磁盘状态不在下一次无关安装重复提示，再次改写仍会命中）。提示策略与 watcher 一致：**活动且可立即解析**（非 `reload_blocked()`、非 git 编辑锁）的 tab 只挂闩、不在这里 post——同一 service tick 的 `resolve_external_change` 决定，干净缓冲静默重载（与 watcher 路径相同），脏缓冲由 announce 只提示一次；**后台 tab 或解析被阻塞的活动 tab** 当场按既有文案 post 一次 `file changed on disk`。复查路径本身绝不重载，脏/流式/编辑锁缓冲保留自己的字节。已知边界：门禁是“真实安装”，porcelain 状态不变的再次改写不会产生新安装（打开文档由 watcher 兜底，复查只覆盖真实安装）；内容相同的 TTL 轮询因 `install_seq` 未前进而不触发任何 stat。 |
| EXT27 | 内核级只读拒绝：`App::git_refuse_read_only()` 在每个写传输的**第一条语句**检查只读闩锁，命中即 post 一次 `Read-only instance` 并返回，`request_*` 从不求值、不 spawn git、不投递回调（绑定侧 `start_git_job` 丢弃回调并返回 0）。覆盖面：`git_run_argv` 的非读 argv、`git_run_shell`（shell 行无法分类，只读实例一律拒绝）、全部 typed 写（stash pop/apply/drop/push、reset、worktree add/remove/lock/unlock/move/repair/prune、tag create/delete、remote add/remove、branch create/delete/rename、fetch/pull/push）、`git_commit_editor`，以及 merge 视图的冲突暂存（`queue_merge_stage` 的 `git add -- <path>`：只读时拒绝暂存、索引不变、缓冲区保持已保存的解决内容、状态行仍为 unmerged）。原始 argv 读由纯函数 `git::argv_is_read_only` 以**保守**白名单放行（拒绝优先）：按首个非选项 token 判定（跳过 `-C`/`-c`/`--git-dir` 等取值全局选项）；status/diff/log/show/rev-parse/rev-list/ls-files/cat-file/merge-base/for-each-ref/diff-tree/blame 仅在没有 `--output` 时放行（diff/log/show/diff-tree 还额外拒绝 `-o` 重定向）；`config` 必须以 `--get`/`--get-all`/`--list`/`-l` 开头并保持该形状（`--get`/`--get-all` 恰好一个键、`--list`/`-l` 无位置参数、禁 `--` 与未知 flag）；`branch` 仅列表/查询 flag（`--list`/`-l`/`--show-current`/`-a`/`-r`/`-v`/`-vv`/`--no-color`/`--column`/`--format=`/`--sort=`）且至多一个 pattern（须有列表 flag），写 flag（`-d`/`-D`/`-m`/`-M`/`-c`/`-C`/`-u`/`--set-upstream`/`--set-upstream-to`/`--unset-upstream`/`--edit-description`/`--track`/`--no-track` 及其 `=` 形式）一律拒绝；`tag` 仅列表/查询 flag（`-l`/`--list`/`--contains`/`--points-at`/`--merged`/`--no-merged`/`--sort`/`--format`/`--columns` 等）且至多一个 pattern，创建/删除/签名 forms（`-d`/`-a`/`-s`/`-f`/`-m`/`-F`/`--cleanup`/`--sign`/`--local-user` 等）一律拒绝；`remote` 仅 `-v`/`--verbose` 或 `show NAME` / `get-url NAME`；`stash` 仅 `list`（`-n`/`--max-count` 的值不计位置参数）与 `show`（至多一个 ref）；`worktree` 仅 `list`（可带 flag）；`symbolic-ref` 仅 `-q`/`--quiet`/`--short`/`--no-recurse-submodules` 加恰好一个位置参数（读取形式），拒绝 `-d`/`--delete`/`-m` 与多位置参数。未知或写形式一律拒绝，子命令前的 `--` 也拒绝；因此部分冷门读会被用户脚本拒绝。内建插件 `writable()` 保留为前置守卫（UI 先拒绝、不弹卡），`run_custom` 的 id 0 分支在只读实例不再叠加 `no git repository`；读路径（status/log/diff/ref 缓存、`status()`、`refresh_status()`、`would_overwrite` 探针、`save_all_dirty` 缓冲保存）不变。 |

### 16.2 真实可用的 Lua API

下面的清单就是 `otter.git` 当前的实际面（与 `src/script/lua-types/otter.lua` 的
manifest 对等）；第五节的设计愿望单（`log`/`show`/`commit`/`merge` 等）
没有逐项绑定，而是由通用异步 runner + 内建插件组合出来。

- 读：`status()`、`panel_selection()`、`refresh_status()`、`read_only()`、
  `would_overwrite(target, op, cb)`、`repo_root()`（绑定的仓库根，UTF-8；无会话 /
  无内核 / 未绑定仓库时为 `""`；status 行的 path 都相对它）。`panel_selection()`
  返回**活动标签**选中行的表，表头行、面板不存在或选中行越界时为 nil；形状随标签
  而定：Status `{tab, path, index, worktree, unmerged, group}`（`index`/`worktree`
  是单字符，`group` 为 `conflicts` / `staged` / `unstaged`）；Branches 与 Tags 都是
  `{tab, name, oid}`（oid 为全 oid）；Remotes `{tab, name}`；History
  `{tab, oid, subject}`；Stash `{tab, ref, message}`；Worktrees
  `{tab, path, branch, current, dirty, locked}`。
- 执行：`run_async(args, cb)`、`run_shell_async(line, cb)`、`cancel(id)`。
- 交互式提交（EXT22）：`commit_editor(cb)` 走内核的 `GIT_EDITOR` 桥。App 把
  `message.txt` 开成「Git commit message」tab；保存并关页后 git 继续，成功/失败
  与普通任务一样经回调结果表返回。未保存关闭或 workspace 切换带
  `cancelled: true`；这类取消投递只填 `cancelled` 与 `code`，`out` / `err`
  为空（workspace 切换时结果可能还没产生）。git 自身超时带
  `timed_out: true`，git 的错误原文在 `err`。App 退出（shutdown）不投递回调。
  返回 job id，或 0（无会话 / 未绑定仓库 / 内核正在关闭）。`cancel(id)` 不能
  取消这类任务（editor 任务不在发现请求表里）：调用方关页即取消，只有
  `shutdown()` 或超时会终止等待。
- 面板：`panel_toggle()`、`diff(range, path, a, b)`、`edit_lock(on)`。
- 面板 ref 列表缓存（EXT21，**无新 API**）：Branches/Tags/Remotes 30 s、
  Stash 10 s、Worktrees 5 s。可见列表在面板 tick 上按自己的 TTL 重取，隐藏
  面板在下一次显示时检查；状态轮询 settle 不再触发 ref 失效，只有 watcher/写后
  refresh 的真实 dirty 或安装才清 `*_loaded`（失效优先于未到期 TTL）。TTL 到期
  的刷新在途时旧行继续显示。TTL 是内部常量，不可配置。
- diff 面板行为（EXT19，**无新 API**）：Status 行按 Enter/双击打开 worktree_vs_index
  时，若该文件在编辑器里打开且有未保存修改，比较的是 **index 与内存 buffer**
  （`git show :<path>` 取 index，快照写临时文件，`git diff --no-index`），完整覆盖
  已保存但未暂存的改动之外再加未保存编辑；无打开 tab 或 buffer 未修改时仍是磁盘
  worktree_vs_index diff。staged 行保持 index vs HEAD；untracked/commit range/
  missing 行不变；worktree 已删除的行、流式文档或超过 8 MiB 的 buffer 也保持磁盘
  diff（快照有界，不把整份内容拷到主线程）。index 读取或临时文件失败时回退磁盘
  diff，不把用户留在无 diff 的状态。同一 buffer 快照（64 位内容键相同）重开只
  聚焦已有 pair；快照变化时先关闭
  该路径的旧 pair 与在途 build 再建新 pair，所以不会叠加显示过期内容的窗格。保存
  后（buffer 变干净）重开自然回到磁盘 diff。
- typed 写：`stash_push(message, cb)`、`stash_pop(index, cb)`、
  `stash_apply(index, cb)`、`stash_drop(index, cb)`、`worktree_remove(path,
  force?, cb)`、`worktree_lock(path, cb)`、`worktree_unlock(path, cb)`、
  `reset(oid, mode, cb)`、`save_all_dirty(cb)`，以及 EXT1 的 `tag_create(name,
  cb)`、`tag_delete(name, cb)`、`remote_add(name, url, cb)`、
  `remote_remove(name, cb)`（名字/URL 由内核校验：空、以 `-` 开头或含控制字符
  的值不 spawn git，回调收到 failed 结果）。EXT15 的 `branch_create(name, cb)`
  跑 `git checkout -b`，**创建并检出**新分支；`branch_delete(name, force?, cb)`
  跑 `git branch -d -- name`，`force` 是显式布尔、`nil` 等同 false，为 true 时
  改用 `-D`；`branch_rename(from, to, cb)` 跑 `git branch -m -- from to`，对
  当前分支同样有效。三个名字都由内核校验（空、以 `-` 开头或含控制字符的值不
  spawn git）。删除一个还有未合并提交的分支时 git 拒绝，错误文本含 "not fully
  merged"，内建插件弹第二张卡「Delete branch <name> anyway?」，「Delete anyway」
  动作复检只读后以 force=true 重试一次；当前分支（git 报 "checked out at" 或 "used by
  worktree"）或已被其它 worktree 使用的分支只保留单卡原错误。
  `on_git_operation` 的 `target` 对 rename 取新名。EXT3 的 `worktree_add(path,
  branch?, mode?, cb)` 把相对 path 解析到仓库根的父目录（仓库内路径被内核
  pre-flight 拒绝）：`mode` 为 `"new"`（在 HEAD 新建 branch）、`"existing"`
  （检出已有 branch）或 `"detached"`（忽略 branch）；省略时空/nil branch 建
  detached、非空建新分支。内建插件的 add 流程在 branch 非空时先用 `git rev-parse
  --verify --quiet refs/heads/<name>` 探测：命中发 existing，未命中发 new；若
  `new` 仍报 "already exists"（探测与添加之间的竞态），只回退 existing 一次、
  不循环。`(path, cb)` 是省略 branch 的简写（detached），`(path, branch, cb)`
  省略 mode；以 `~` 开头的 path 直接拒绝（不展开、不建字面 `~` 目录，返回 0）。
  `on_git_operation` 的 `target` 是用户输入的原始串：相对路径保持相对，不做
  归一化。`worktree_remove(path, force?, cb)` 的 `force` 是显式布尔，`nil`
  等同 false；其它非布尔类型直接警告并返回 0（不回调）。首次以 force=false
  调用；内核因 dirty/unpushed 拒绝时错误文本含 "force required"，内建插件弹
  第二张卡「Remove worktree <path> anyway?」并在 Force 动作复检只读后以
  force=true 重试一次；locked/prunable/路径不存在等其他失败只保留单卡的原错误。
  `(path, cb)` 仍是省略 force 的简写。`worktree_prune(cb)` 只清掉目录已消失的
  管理记录，成功文案是 `Prune complete`（空跑也如实报告）。typed worktree 写
  在没有绑定仓库时返回 0 并不回调。
- 网络（EXT20）：`fetch(remote?, cb)`、`pull(cb)`、`push(remote?, cb)` 三个
  typed 写，全部提交到 network lane（`k_network_timeout`，120 s），不占本地
  status/写队列。`remote` 省略、`nil` 或 `""` 都表示 git 默认远程，命令分别是
  `git fetch`、`git pull --no-edit`、`git push`；非空 remote 作为位置参数追加，
  并由内核复用 `valid_name`（`-` 开头或含控制字符的值以 id 0 的 failed
  结果收口，**不 spawn git**；空串表示默认远程，不会走到校验），所以调用值
  永远不会变成选项。`pull` 不接受
  remote，固定带 `--no-edit`，因此合并不打开编辑器。回调的参数规则：尾随
  function 必需；remote 必须是 string 或 nil（nil = 默认），否则一条警告并返回
  0、不注册回调。认证限制：runner 统一注入 `GIT_TERMINAL_PROMPT=0`，git 自身的
  终端凭据提示不出现；HTTPS 凭据必须由已配置的 credential helper（或 SSH
  key/agent）提供，缺失时 fetch/push 直接以 git 的错误文本失败，Otter 不提供
  凭据输入 UI。注意 ssh/GPG 自己仍可能通过 `/dev/tty` 询问 passphrase 或 host
  key（从终端启动 Otter 时），直到 120 s 网络超时才被杀掉；需要全非交互时请用
  ssh-agent 或 BatchMode 配置。
  成功/失败都通过回调结果表返回；内建插件成功时刷新状态并发
  `on_git_operation`（见 16.1 EXT20），三者都不入 undo 栈。typed 直调在
  没有绑定仓库时返回 0 且不回调；只读实例的 typed 写由内核在 `request_*`
  之前拒绝（返回 0、不回调，并 post 一次 `Read-only instance`），与原始
  argv / shell / 提交编辑器一致——内建命令的 `writable()` 只是前置守卫。
- worktree move/repair（EXT9）：`worktree_move(from, to, cb)` 跑
  `git worktree move -- <from> <to>`，`worktree_repair(path, cb)` 跑
  `git worktree repair -- <path>`（裸 `repair` 只报告坏掉的 gitdir、不重连
  手工移动的 worktree，所以 path 必填）。两条路径复用 `worktree_add` 的校验：
  空/非串/以 `~` 开头直接返回 0 不回调，相对路径解析到仓库根的父目录后须绝对；
  目标已是 worktree 或位于某个 worktree 内由内核 pre-flight 拒绝。成功发
  `on_git_operation {op="worktree_move", target=<to 原串>}` /
  `{op="worktree_repair", target=<path 原串>}`；无绑定仓库时返回 0 并不回调。
  面板 Worktrees 右键为七行（Add worktree… / Remove / Lock / Unlock / Move… /
  Repair… / Prune stale）；`<leader>g M` 与 `<leader>g E` 是同一命令的直达键。
  Move 先拒当前 worktree（插件看 `row.current`；typed 直调再由 binding 按
  `from` 与 workspace root 归一相等拒一次），prompt 预填 `<from>-moved`，无
  确认卡。移动的拒绝面：当前 worktree 由内核 pre-flight 先拒（repo_root 等于它、
  或位于它内部都算），文本是 “cannot move the current worktree”，先于 git 运行
  ——所以 repo_root 就是 main 时走的也是这一条，而不是 git 的 “is a main working
  tree”；locked 由 git 拒；dirty 允许移动（可逆）。Repair 预填选中行路径，输入与
  它归一后相同即拒绝（“Enter the new path after the manual move”），空值拒绝
  （“A worktree path is required”）。移动/修复没有跨进程协调：其它 Otter 实例
  或终端若仍持有被移动的 worktree，POSIX 上路径立即失效、Windows 上可能共享
  冲突，那边的保存可能失败。
- worktree undo/redo（EXT18）：内建 Add / Remove 成功后各记一条工作树记录
  （见 16.1 EXT18），这是唯一入栈的工作树操作；lock/unlock/move/repair/prune
  与 typed 直调都不入栈。记录不动 HEAD，所以 undo/redo 不走 HEAD 快照与
  「外移拒绝」，而是在记录的 `path` 上重放逆操作：add 的 undo 是 remove
  （先 force=false，内核报 "force required" 时弹「Remove worktree <path>
  anyway?」卡；Cancel 与失败都保留记录。卡片打开前先释放 undo 闩锁，关闭卡片
  或 Cancel 不会卡住后续 undo；Force 动作确认记录仍在栈顶、复检只读后重新取
  闩锁并以 force=true 重试一次）；remove 的 undo 是按同路径重新
  add，`branch` 非空以 `existing` 检出（分支在 remove 后仍然存在）、为空以
  `detached` 重建。add 的 undo 把记录里的原串交给 remove，相对路径在此时按
  仓库根父目录解析成绝对路径。redo 重放原方向（add 再 add、remove 再
  remove），remove 方向同样先 force=false 并复用强制卡。成功后才把记录从栈上
  弹到另一侧并发 `on_git_operation {op="undo"|"redo", target=<worktree
  path>}`、刷新状态；一次只跑一个操作、workspace 变更清栈、只读实例在命令
  入口即拒绝。强制移除丢弃的本地改动与未推送提交无法由 undo 恢复（re-add 只
  重建路径与分支检出）。
- 配置（L6）：`otter.git.config = { smart = { stash_prefix }, commit = { template },
  status = { ttl_ms, untracked }, history = { all }, undo = { mode },
  conflict = { auto_open } }`；
  `otter.git.set_status_ttl(ms)`（整数
  100..60000，否则 false + 一条警告）、
  `otter.git.set_untracked_mode("normal"|"all")`（见 EXT5）、
  `otter.git.set_history_all(all)`（布尔，见 EXT8）。
- 未跟踪枚举（EXT5）：`otter.git.set_untracked_mode("normal"|"all")`（非法值
  false + 一条警告）与配置 `otter.git.config.status.untracked`；默认 `normal`
  （`-unormal`，未跟踪目录聚合为一行 `dir/`），`all`（`-uall`）逐文件列出，
  行数会显著放大。setter 仅在值变化时 `mark_dirty()`（同值重复调用是空操作），
  模式在**下一次** status 刷新生效；在途的旧模式结果允许先安装一次，不主动
  作废。`all` 主动放弃大仓库的截断防爆：8 MiB / 10s 上限下，status 或 overwrite
  探针遇截断即报 failed 并保留旧快照（不会装上截断的半截状态），smart checkout /
  merge 因此中止，用户需切回 `normal`。overwrite 探针同模式运行：`-unormal`
  的 `dir/` 匹配不到 `dir/file`，所以 `all` 下嵌套未跟踪文件与目标新增路径的
  碰撞才会被看见；反向边界是已知限制——目标新增的是文件 `dir` 而本地未跟踪的是
  目录 `dir/` 时，精确匹配在 `normal` 与 `all` 下都不报。merge 冲突读取固定
  `-unormal`（冲突只读 unmerged 行，`-uall` 零收益且可能把冲突检测拖成 failed）。
  配置值只在变化时应用，缺失/非法不覆盖显式的 setter；配置从 `all` 移除（nil）
  后已应用的 `all` 保持生效（与 `status.ttl_ms` 的 latch 先例一致），切回
  `normal` 需显式调用 setter 或配置。
- History 范围（EXT8）：`otter.git.set_history_all(all)`（非布尔 false + 一条
  警告）与配置 `otter.git.config.history.all`（默认 false）。false 只列 HEAD 的
  祖先；true 时首页与每一页翻页都由 `request_log` 在 `"log"` 后插入
  `HEAD --branches --remotes --tags`，列出当前 HEAD、本地/远程分支与 tag 可达
  的提交。显式三旗标只遍历 refs/heads、refs/remotes、refs/tags 三个命名空间，
  因此 reflog 与 `refs/stash`、`refs/notes`、`refs/replace`、`refs/bisect` 的
  WIP 都不进入列表；不加 `--graph` / `--decorate` / `--topo-order`。行 id 与
  subject 原样保留，所以跨分支行可直接用于 EXT7 的 cherry-pick。一次 `git log`
  对多 ref 可达的同一提交只输出一次，因此**在 ref 集合不变的前提下**两页并集
  既不重复也不缺行；`--skip` 偏移在翻页之间若 ref 集合变动（新提交、fetch、
  tag 移动）会带来固有漂移：可能漏一行或重一行，重取首页即可收敛。默认按提交
  时间倒序（不是拓扑序），merge 两侧的交错顺序不代表图结构；subject 相同的
  不同提交仍各有独立行。分页与空态语义不变（仍是一页 100 行、`--skip` 偏移、
  空仓库 “No commits”）。大仓库成本：三个旗标的遍历面是全部本地/远程分支与
  tag，深页的 `--skip` 线性扫过前缀，单次读取受 30s local 超时
  （`k_local_timeout`）约束——ref 越多、翻得越深越慢。setter 仅在值变化时写
  内核并 `invalidate_all()` 失效 `Log_cache`、复位 History 的 `has_more`、
  对可见 History 页立即清空旧行（显示 “Loading history…”）并重取首页（同值
  重复调用空操作）；在途的旧范围页随失效被作废（代际不匹配的结果直接丢弃）。
  配置值只在变化时应用，缺失/非法不覆盖显式 setter；配置移除（nil）后已应用
  的 `true` 保持生效（与 `status.ttl_ms` / `status.untracked` 的 latch 先例
  一致）。
- 面板配置（EXT4 / EXT17）：`otter.git.panel = { position, tab_order,
  default_tab, tabs_enabled, collapse_on_conflict }`。默认
  `position = "left"`、七标签原顺序、`default_tab = "status"`、
  `tabs_enabled` 为全七标签、`collapse_on_conflict = true`；非法
  `position` 回 `left`、非布尔 `collapse_on_conflict` 回 `true`、
  `tab_order` 非数组/空/全非法时回默认，有效项去重并保留配置槽位，缺省项按
  默认顺序补齐（默认配置下标签条与活动标签字节级不变）。`default_tab` 只
  接受七个契约名之一，非法/缺失回 `"status"`；它只在**首次显示**时选中：
  该标签被禁用时先回 `status`（若启用）再回第一个启用项。后续 show 不重置
  用户已切换的标签，只有配置把当前活动标签禁用时才落到 `default_tab`（若
  启用）或第一个启用项；面板被销毁后重建（Lua reload / `otter.panel` 重建）
  视为新面板，`default_tab` 会再次生效。`tabs_enabled` 是契约名的 1-based 数组，未知项与
  重复项丢弃（保留首次出现）；缺失、空数组或全非法时视为全开，标签条永不
  为空；启用项保持 `tab_order` 的顺序，next/prev 只在启用项间循环。PRD
  草图的 `tabs.enabled` 在扁平表上写作 `tabs_enabled`。面板**首次显示**时按
  `position` 停靠：left 在 files 之后
  （无 files 时最左）满高，right 置顶层 row 末尾满高，bottom 把整棵编辑器树
  包在 column 上方、git 占满下方全宽。面板已显示时的配置改动在**下一次
  show/toggle** 生效（hide + show；停靠侧变化会先拆掉旧 leaf 再重建）。
  `tab_order` 只置换标签条，活动标签按 kind 身份保持，因此重排不会改变当前
  页。`collapse_on_conflict` 在面板可见且状态快照出现 unmerged 行时，把 git
  面板比例压到 `Layout_node::kMinRatio` 并记住原比例；首个没有 unmerged 行
  的快照恢复原比例。只在边沿触发：冲突未解时用户手动拖动/调整不会被抢回，
  正在进行的 seam 拖拽期间也不抢（下一 tick 再判）；恢复请求会先钳到
  `[kMinRatio, 1 - kMinRatio]`，记忆比例超出该带时也不会困在最小宽度。
  position 的停靠只作用于 App 内建的 `git` 面板（`dock_git_panel` 管理的叶）；
  `otter.panel.create(id, "git")` 用其它 id 创建的 git 视图不经 `dock_git_panel`，
  因此不受 position 影响；但它仍按 kind 分派，会应用 tab_order，并接管内建 git
  面板（既有隐患，记入积压）。
- 声明字段：`otter.git.menu`、`otter.git.custom_commands`、`otter.git.undo_mode`、
  `otter.git.config`、`otter.git.panel`（每次状态重建归零）。
- 钩子：`on_git_repo` / `on_git_status`（C++ 发射）；`on_git_operation`
  `{op, target}` 与 `on_git_conflict` `{op, target, out}`（内建插件经
  `otter.hook.emit` 发射，替换插件即失去这两个钩子）。`op` 取值：
  `stage`/`unstage`/`commit`/`checkout`/`merge`/`rebase`/`revert`/`cherry_pick`/
  `stash_pop`/`stash_apply`/`stash_drop`/`worktree_add`/`worktree_prune`/
  `worktree_remove`/`worktree_lock`/`worktree_unlock`/`worktree_move`/
  `worktree_repair`/`undo`/`redo`/
  `tag_create`/`tag_delete`/`remote_add`/`remote_remove`/
  `branch_create`/`branch_delete`/`branch_rename`/`fetch`/`pull`/`push`；
  冲突钩子的 `op` 为 `merge`/`rebase`/`revert`/`cherry_pick`/`stash_pop`/
  `stash_apply`/`pull`，`out` 是点名冲突的命令输出。
  `fetch`/`push` 的 `target` 是 remote（默认远程为 `""`），`pull` 为 `""`。
  revert 的成功 `on_git_operation` 与冲突 `on_git_conflict` 的 `target` 统一为
  7 位短 oid（与成功侧一致），`out` 仍是冲突输出原文。
- 单提交 revert（EXT6）：History 右键 `Revert commit` 或 `<leader>g v` 跑
  `git_revert_commit`（`git revert --no-edit <oid>`；revert ADD 历史不重写，
  所以没有确认卡）。成功发 `on_git_operation {op="revert", target=短 oid}`
  并记一条 undo；冲突（code 1 且输出点名 CONFLICT）时 HEAD 不动、不记 undo，
  发 `on_git_conflict {op="revert", target=短 oid, out=原文}`，随后按本节自动
  打开首个冲突文件。冲突提示引导用户从 Status 页解决后用 History → Abort
  revert，或直接 Commit 收尾。`git_revert_abort` 先弹确认卡（标题
  `Abort revert?`，正文 `Uncommitted conflict resolutions will be lost.`，动作
  Abort / Cancel；卡内动作复检 `otter.git.read_only()`），确认后跑
  `git revert --abort`：只读实例在卡之前即拒绝、成功刷新状态并提示
  `Revert aborted`、不记 undo、不发 operation 钩子；没有进行中的 revert 时
  git 报 128，通知为原文。staged 改动
  与 merge commit 都由 git 原文拒绝（后者含 `no -m`）。不提供 `--continue`：
  它会打开编辑器并可能丢掉原提交信息，用 Status 页的 Commit 收尾即可。
- 单提交 cherry-pick（EXT7）：History 右键 `Cherry-pick commit` 或
  `<leader>g p` 跑 `git_cherry_pick_commit`（`git cherry-pick <oid>`；复用原
  提交信息所以不传 `--no-edit`，ADD 历史不重写，没有确认卡）。成功发
  `on_git_operation {op="cherry_pick", target=短 oid}` 并记一条 undo；冲突
  （code 1 且输出点名 CONFLICT）时 HEAD 不动、不记 undo，发
  `on_git_conflict {op="cherry_pick", target=短 oid, out=原文}`，随后按本节
  自动打开首个冲突文件。冲突提示引导用户从 Status 页解决后用 History →
  Abort cherry-pick，或直接 Commit 收尾。`git_cherry_pick_abort` 先弹确认卡
  （标题 `Abort cherry-pick?`，正文 `Uncommitted conflict resolutions will be
  lost.`，动作 Abort / Cancel；卡内动作复检 `otter.git.read_only()`），确认后跑
  `git cherry-pick --abort`：只读实例在卡之前即拒绝、成功刷新状态并提示
  `Cherry-pick aborted`、不记 undo、不发 operation 钩子；没有进行中的
  cherry-pick 时 git 报 128，通知为原文。merge commit 不传 `-m`，由 git 原文
  拒绝（含 `no -m`）。补丁已在 HEAD（重复 pick 同一提交，或该补丁已随别的
  提交进入 HEAD）时 git 仍写 `CHERRY_PICK_HEAD` 但不产生提交，以非 0 退出并在
  输出里写 `now empty`；插件按空补丁处理：刷新状态、提示 `Nothing to apply —
  this commit is already in HEAD (use History → Abort cherry-pick to clear it)`、
  不发 operation 钩子、不记 undo，`Branch_status.cherry_picking` 期间为 true，
  用 History → Abort cherry-pick 清掉。History 默认只列 HEAD 的祖先；把
  `otter.git.config.history.all` 设为 true（或调用 `set_history_all(true)`，
  EXT8）后改为 `git log HEAD --branches --remotes --tags`，其它本地/远程分支与
  tag 的提交也进入列表，跨分支 cherry-pick 直接从 History 选取即可（reflog、
  stash、notes 不在范围内）。
- History 右键 `Checkout`（EXT16，第二槽，紧跟 Open commit）与 Branches 单击预览：
  选中 History 行跑 `git_history_checkout`，即 `git checkout --detach <oid>`，HEAD
  移向该提交但保持 detached（不改写历史、无确认卡）。成功发
  `on_git_operation {op="checkout", target=7 位短 oid}` 并记一条 `checkout` undo，
  Undo 按记录的前态恢复（原分支用 `git checkout <branch>`，原 detached head 用
  `--detach <head>`）；失败只留原文、不记 undo。History 菜单因此为七行（Open
  commit / Checkout / Copy hash / Revert commit / Abort revert / Cherry-pick
  commit / Abort cherry-pick）。另：Branches 单击一行打开该分支尖端提交的只读
  详情（与 History 的 Enter/双击用同一个 `open_commit_detail` 缓冲），Enter 与
  双击仍走 smart checkout；Branches 的 `panel_selection` 因此为
  `{tab, name, oid}`。SDL 把一次真实双击拆成两次按下（clicks=1 再 clicks=2）：
  第一次按下已打开详情，第二次按下执行 checkout，所以双击会在检出后留下该提交的
  只读详情页——与文件树「首次点击已生效」的既有模型一致，不额外做延迟判定。
  `on_git_operation` 的 `checkout` target 因此在 smart checkout 中是分支名，在
  History Checkout 中是 7 位短 oid。
- 状态动作的 rename 双路径（包 A 确认评审修复）：Status 页一条 staged rename
  （index `R`，可再带 worktree `M`/`D`）同时欠两个路径的状态——索引里旧路径
  `orig_path` 的删除与新路径 `path` 的新增。`git_unstage` 用一次
  `reset -q -- <path> <orig_path>` 把两者一起退回（只 reset 目标会留下半截
  rename）；`git_discard` 同样先 reset 两路径，再从 HEAD 单独
  `checkout -- <orig_path>` 恢复源文件；目标在 reset 后成了未跟踪文件、留在磁盘
  （删除归文件树，worktree 侧为 `D` 的 `RD`/`AD`/`CD` 不再声称“留在磁盘”）。
  卡片前的快照守卫是快路径：维护的快照里若已出现旧路径就直接拒绝。但重建旧路径
  只动工作区、不碰 `.git`，watcher 不会失效快照，TTL 窗口内快照仍可能是旧的；
  因此卡片动作在 reset 之前再用
  `otter.file.exists(repo_root() .. "/" .. orig_path)` 直接复检工作区——存在即
  提示 `The old path has its own changes; discard them first` 并中止，绝不让
  checkout 覆盖用户重建的文件。`otter.file.exists(path)` 是只读探针：绝对路径
  直通，相对路径按文件树根解析，参数错误答 false。
- merge abort（G18-EXT10）：L3 smart merge 冲突后，Branches 右键 `Abort merge`
  或命令面板跑 `git_merge_abort`。命令先弹确认卡（标题 `Abort merge?`，正文
  `Uncommitted conflict resolutions will be lost.`，动作 Abort / Cancel；卡内
  动作复检 `otter.git.read_only()`），确认后跑 `git merge --abort`（本质是
  `reset --merge`）：只读实例在卡之前即拒绝、成功刷新状态并提示 `Merge
  aborted`、不记 undo、不发 operation 钩子。没有进行中的 merge 时 git 报 128，
  通知为原文；另有 128 情形：冲突已解决但某个 auto-merged 文件（已暂存、工作区
  干净）又被未暂存编辑改过时，`reset --merge` 拒绝丢弃该改动并报 `Entry
  '<path>' not uptodate. Cannot merge.`（原文透传，merge 保持进行中）。解决冲突
  后用 Status 页 Commit 收尾是另一出口（与 revert/cherry-pick 一致，不提供
  `--continue`）。plain 与 stashed 两处冲突提示都改为互斥出口：`resolve them,
  then Commit to finish; or use Branches → Abort merge to discard the merge`
  （stashed 分支追加 `your local changes stay stashed (pop them from the Stash
  tab after abort)`）。stashed merge 冲突时 stash 尚未 pop，abort 不回滚该
  条目：用户到 Stash 页 Pop 取回本地改动。
- rebase（G18-EXT11）：Branches 右键 `Rebase onto…` 或 `<leader>g o` 把**当前
  分支**重放到选中行上。先弹确认卡（标题 `Rebase onto <target>?`，正文 `Local
  history will be rewritten.`，动作 Rebase / Cancel；卡内动作复检
  `otter.git.read_only()`）；选中行就是当前分支时直接提示 `Cannot rebase <name>
  onto itself`、不弹卡（状态快照还没装上时不做这个预判，交给 git 用 up to date
  回答；detached HEAD 没有分支名可比，照常交给 git）。确认后跑
  `git rebase --no-autostash <target>`，不预检脏树；`--no-autostash` 让用户
  全局 `rebase.autoStash` 不改变行为，有未提交改动时 git 的 `cannot rebase…`
  原文直接作为错误通知，仓库不动。成功分两种：输出含 `up to date`（同态）只
  提示 `Already up to date`，不记 undo、
  不发 operation 钩子；真正重放时刷新状态、按 before/after 的 head+branch 记
  一条 `kind = "rebase"` 的 undo（label `rebase onto <target>`），发
  `on_git_operation {op="rebase", target=<target>}` 并提示 `Rebased <当前分支>
  onto <target>`。undo 是 soft reset：当前分支 ref 回到重放前的 head，工作区
  保持重放后的内容。冲突（code 非 0 且输出点名 CONFLICT）时 HEAD 停下、不记
  undo，刷新状态并发 `on_git_conflict {op="rebase", target=<target>, out=原文}`，
  随后按本节自动打开首个冲突文件；提示让用户解决后在终端跑 `git rebase
  --continue`，或走 Branches → Abort rebase。本版**不接 `--continue`/`--skip`**：
  收口提交需要交互式编辑器桥（K10），先在终端完成，或 abort。rebase 把当前
  分支的提交逐个重放到目标之上，因此 merge commit 默认被丢弃（历史线性化；
  本版不传 `--rebase-merges`）。Branches 同栏的 `Abort rebase` /
  `<leader>g O` 跑 `git rebase --abort`：确认卡（标题 `Abort rebase?`，正文
  `Uncommitted conflict resolutions will be lost.`，动作 Abort / Cancel、卡内
  只读复检）→ 成功刷新状态并提示 `Rebase aborted`、不记 undo、不发 operation
  钩子；没有进行中的 rebase 时 git 报 128（`no rebase in progress`）原文透传。
  rebase 在飞期间由插件本地 `rebase_running` 闸门串行化：再发 rebase、smart
  checkout/merge、undo/redo 都提示 `Another git operation is in progress` 并
  拒绝，不产生副作用；完成回调（成功 / 失败 / 超时 / 取消 / id=0）在所有路径
  清零。切换 workspace 不做额外协调：repo 换代让在飞任务以 cancelled 收口，
  闸门随之清零，新仓库不继承旧仓库的进行中状态。
  rebase 与其它本地命令共用 30s `k_local_timeout`：超时回调刷新状态并提示
  `Rebase timed out — the repository may be mid-rebase; use Branches → Abort
  rebase if needed`。非冲突失败（rebase-apply 补丁失败、钩子失败等）同样刷新
  状态：若 `otter.git.status().branch.rebasing` 仍为真，提示 `Rebase stopped —
  <git 原文>; resolve it, then run git rebase --continue in a terminal, or use
  Branches → Abort rebase`（保留原文并给出收口出口）；没有进入 rebase 的失败
  （脏树、参数错误）维持原文错误通知。
- 冲突后自动打开（G18-EXT2）：`on_git_conflict` 发射时只置一次性闩锁（钩子内的
  `refresh_status()` 是异步的，此刻还读不到冲突行）；随后 `on_git_status` 装上快照
  时，若闩锁仍在，就扫快照的 unmerged 行并打开**第一个可打开的**冲突文件
  （`repo_root() .. "/" .. 相对 path`，经 `otter.filetree.open` 把焦点交给编辑器）。
  只有两侧都删除的 unmerged 行（`index` 与 `worktree` 均为 `D`，即 DD）跳过：
  工作区里没有该文件，打开只会追加一条 `Open failed`，违背“不发新通知”；UD
  （我们改、对方删）与 DU（我们删、对方改）的工作区保留了一侧内容，文件存在，
  照常参与“打开第一个”。若 unmerged 行全部是 DD，按无可用行处理——清闩锁、不
  打开。每个冲突事件最多开一次：打开前先清闩锁，打开失败不重试；
  连续 3 次快照都没有 unmerged 行就丢弃闩锁；repo / workspace 切换同样清闩锁。
  让路：目标文件已在聚焦 pane 打开且 `modified` 时不切（`otter.tab.list()` 只覆盖
  聚焦 pane；比较前两侧把 `\` 归一为 `/`，Windows 上再折叠大小写。符号链接 / 8.3
  长名等身份拼写差异可能漏配，此时守卫不生效，但 `open_path` 仍按规范身份切到已
  有缓冲，不会丢数据）；`otter.state.current()` 处于 mx / prompt / popup / fuzzy /
  browser / references / panel（字体选择器等 redirect 列表）时不抢键盘；聚焦面板的
  `otter.panel.kind()` 为 `terminal` 时同样让路；只读实例不拦。开关是
  `otter.git.config.conflict.auto_open`（缺省 true）。自动打开不发新通知，既有通知
  文案不变。**策略全在内建 `git.lua` 里，替换该插件即失去这个行为**（V4 的实际
  形态是冲突缓冲上的标记着色 + Accept 动作，不是独立窗格）。

### 16.3 明确延后（不实现）

- `diff.colors` 调色板配置。
- `timeouts{}` 配置（超时为内核常量）。
- 动态面板键的三表 Lua 绑定（面板键仍走内核 `bind_default_keys` + `<leader>g`）。
- K5：逐行 stage 的 diff 选行 UI（内核 patch builder 与
  `request_apply_patch` 已备，V3 明确不做 diff 内 stage）。
- V2：右键 "Open in New Window"。
- L1：`:git <subcommand>` 命令族（现在只有两个汇总命令：`git` 与 `git_files`，子命令
  没有逐个注册）。
- K8：dirty 检测之外的 unpushed 判定只在分支有 upstream 且非 detached 时生效；
  无 upstream 分支的独有提交不会触发二次确认（文档声明，移除仍按 git 语义）。

### 16.4 范围外（有意偏离 PRD 的地方）

- `OTTER_NO_GIT`：App 构造时读到就不建 git client / 状态缓存 / log 缓存，Git 面整体
  缺席。它只给无头测试夹具用（headless 套件默认开着，需要 git 的用例用
  `Scoped_env_var` 临时清掉），不是给用户的功能开关，也不打算做成配置项。
- argv runner 额外注入 `LC_ALL=C` / `LANG=C`：PRD 只列了 `GIT_TERMINAL_PROMPT` 与
  `GIT_OPTIONAL_LOCKS`；这两个是实现自己加的，为的是让 "not a git repository" /
  unborn-HEAD 这类失败分类在本地化系统上仍然可辨认。shell 路径不注入（见 EXT24）。
- worktree 列表用 `git worktree list --porcelain -z`（NUL 分帧，路径里带空格也安全）；
  老 git 不认 `-z` 时以 exit 129 回退到同数据的行分帧 `--porcelain`。
