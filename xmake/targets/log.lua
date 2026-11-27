-- Cross-cutting helpers with no OS or domain dependency. Logging lives here
-- (not in platform: there is nothing per-OS to implement) and is
-- self-contained: no third-party logging dependency.

target("log")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_files("$(projectdir)/src/log/*.cpp")
