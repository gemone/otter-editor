-- Platform layer: OS-level services behind platform-neutral interfaces.
-- Directory resolution now (one posix implementation covers Linux and
-- macOS per the 2026-11-03 XDG ruling); win32 lands with its consumers
-- (DynamicLibrary/compiler with the grammar stage, Transport with LSP,
-- watcher/PTY later). Zero #ifdef in business code: the file choice
-- happens here, at build time.

target("platform")
    set_kind("static")
    set_languages("c++23")
    add_files("$(projectdir)/src/platform/*.cpp")
    if is_plat("windows") then
        add_files("$(projectdir)/src/platform/win32/*.cpp")
    else
        add_files("$(projectdir)/src/platform/posix/*.cpp")
    end

-- Process primitives (spawn + stdio pipes + wait + exit code), shared by
-- the LSP transport and the compiler invocation. One implementation per
-- platform; POSIX uses poll on anonymous pipes, Windows uses named pipes
-- with overlapped I/O so reads and writes stay non-blocking and cancellable.
target("process")
    set_kind("static")
    set_languages("c++23")
    add_deps("platform")
    if is_plat("windows") then
        add_files("$(projectdir)/src/process/win32/*.cpp")
    else
        add_files("$(projectdir)/src/process/posix/*.cpp")
    end
