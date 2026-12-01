# ASan 车道（asan lane）

树内一等 ASan 车道：项目自身的所有 target 用 AddressSanitizer 插桩，第三方包不插桩，
放在独立 build 目录，永不与默认车道混目录。

## 调用

    XMAKE_DOWNLOADER=curl xmake f -o build-asan --asan=y -y
    XMAKE_DOWNLOADER=curl xmake -y          # 默认目标（otter 二进制 + 库）
    XMAKE_DOWNLOADER=curl xmake test -y     # 全部测试（按需构建测试 target）

单跑一个套件：`xmake build -y test_script && xmake run -y test_script`。
`xmake test -y` 需要带 LSan 抑制（否则 test_script 退出期报噪声、exit=1）：

    export LSAN_OPTIONS=suppressions=$PWD/tests/lsan.supp

CI 里 `asan` job 与此一致（ubuntu-26.04 + macos-26），并已随首个双 runner 全绿
（46129212860）翻转为**阻塞**——本地分类成立：规划预言的 macOS 伪影未复现，
各自的 windows/mac 抖动已树内修复（windows 套件串行化；layout 自别名 move-assign
UAF）。

## 车道规则（option 的 after_check 守卫，xmake.lua）

- Linux/macOS only：`xmake f --asan=y` 在 Windows 上直接 raise（v1 无经过验证的
  MSVC/clang-cl + 本地包移植的 ASan 组合）。
- 禁入默认 build 目录：builddir 为默认 `build` 时 raise —— ASan 对象混进默认车道的
  对象树后，之后的一次默认车道构建会静默链接它们（未定义 `__asan` 符号 / 二进制悄悄
  损坏）。守卫查询 `config.get("builddir")`（xmake 3.1.2 的正确键，已在 .xmake 配置里
  验证存储键名）。
- 只插桩项目 target：每个 target 块内 `otter_asan_policy()` →
  `set_policy("build.sanitizer.address", true)`（xmake.lua 定义的全局 helper，在 target
  块内调用时绑定到该 target）。**不得**在根作用域 `set_policy`：xmake 会把项目级
  sanitizer 策略传进包构建（`configs.asan`，见 xmake 的
  modules/private/action/require/impl/package.lua 的 `_init_requireinfo`），包就跟着插桩了。
- 守卫写在 option 的 `after_check` 脚本作用域而非 xmake.lua 根作用域：xmake 3.1.2 的
  根作用域沙箱拦截 error/raise/pcall/assert（实测均报 "unknown interface"，连 import
  也拦），脚本作用域才允许 raise。
- gen-lua-types 硬编码 projectdir()/build（xmake.lua 的 `gen-lua-types` task 的
  on_run），在 build-asan 下会去读默认车道的二进制 —— 已知 v1 限制，重新生成 Lua 类型必须回默认车道跑。

## 切换车道

`xmake f` 是合并语义：车道之间切换必须显式复位两个键，否则下一个构建仍落在 build-asan：

    XMAKE_DOWNLOADER=curl xmake f --asan=n -o build -y

注意一个**安全但静默**的边缘：已缓存 `--asan=y` 的车道若只改 `-o` 或 `--mode` 重配
置，xmake 会自行把 asan 复位为 false（复现 3 次、无任何诊断输出）。终态仍然安全——
旗标与 builddir 联动变动，ASan 对象与非 ASan 对象永远不会混在同一 build 目录（这正是
守卫要防的 glibc sysmalloc 断言事故）——但车道退出时没有任何提示；回该车道需显式重传
`--asan=y`。

## 现状（2026-11-28 分类，Linux/clang 本地证据）

- **test_app：无 lane 产物。** 套件默认以 `OTTER_LOG_LEVEL=none` 运行
  （tests/env_helper.h 防止日志灌满测试管道的 64 KiB 缓冲），复现 `startup failed:` 一类
  日志证据时须显式 `OTTER_LOG_LEVEL=debug xmake test ...` —— 环境里已设置的值优先于
  helper 的默认 `none`。规划阶段预言的 4 个 save-in-flight 用例（app_test.cpp:985,
  1033, 1076, 1514 的 `app.run()==1` + stderr `startup failed:`）在本机不复现：两轮
  全量运行 292/292 全绿、exit=0，日志中无任何 `startup failed:` 行。结论：按证据分类为
  未复现（而非环境外因），CI 不加 doctest 排除；若 macos-26 runner 复现，按原计划补
  `-tc=` 排除并在该步注释里引用那行 stderr。
- **test_script：LSan 退出期滞留噪声。** 92/92 全绿后，退出时 LSan 报 11608 B / 49
  处分配（全 indirect）：经 `App::open_syntax_for`（src/app/app.cpp:1463）打开的
  tree-sitter query/parser 状态滞留到进程退出（另有 1 obj / 128 B 经
  `App::wire_tab`）。按计划用帧级抑制（tests/lsan.supp，经 `LSAN_OPTIONS=suppressions=`
  注入）而非 `detect_leaks=0`；抑制后 exit=0。
- **test_focus：干净。** 16/16，无抑制即可 exit=0。
- CI `asan` job 已翻转为阻塞（首个双 runner 全绿后）。
  首轮 CI 证实本分类后把该字段去掉（test_app 若在 macos 复现产物，同时补 doctest
  排除）。
