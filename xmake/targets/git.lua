-- Git integration (stage 18). The CLI runner is the single process exit
-- for git; the client, the state cache and the patch parser build on it.
-- Depends on process (spawn + pipes) and log only; no UI, no SDL types, so
-- the module stays testable without a window.

target("git")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("process", "log", "platform")
    add_files("$(projectdir)/src/git/*.cpp")
