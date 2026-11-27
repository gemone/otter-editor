-- Platform layer: OS-level services behind platform-neutral interfaces.
-- Directory resolution now (one posix implementation covers Linux and
-- macOS per the 2026-11-03 XDG ruling); win32 lands with its consumers
-- (DynamicLibrary/compiler with the grammar stage, Transport with LSP,
-- watcher/PTY later). Zero #ifdef in business code: the file choice
-- happens here, at build time.

target("platform")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_files("$(projectdir)/src/platform/*.cpp")
    if is_plat("windows") then
        add_files("$(projectdir)/src/platform/win32/*.cpp")
        -- The c_toolchain implementations run a child process, so they
        -- compile into the process target below (platform cannot depend
        -- on it: process depends on platform).
        remove_files("$(projectdir)/src/platform/win32/c_toolchain_win32.cpp")
    else
        add_files("$(projectdir)/src/platform/posix/*.cpp")
        remove_files("$(projectdir)/src/platform/posix/c_toolchain_posix.cpp")
    end

-- Process primitives (spawn + stdio pipes + wait + exit code), shared by
-- the LSP transport and the compiler invocation. One implementation per
-- platform; POSIX uses poll on anonymous pipes, Windows uses named pipes
-- with overlapped I/O so reads and writes stay non-blocking and cancellable.
-- The C toolchain (c_toolchain_*.cpp) compiles here for the same reason:
-- its compile_shared_lib spawns the compiler through this layer.
target("process")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("platform")
    if is_plat("windows") then
        add_files("$(projectdir)/src/process/win32/*.cpp")
        add_files("$(projectdir)/src/platform/win32/c_toolchain_win32.cpp")
    else
        add_files("$(projectdir)/src/process/posix/*.cpp")
        add_files("$(projectdir)/src/platform/posix/c_toolchain_posix.cpp")
    end
