-- librio: Rio's embeddable terminal core (PTY + VT state + a C pull-render
-- API), built from the pinned upstream tag with cargo. MIT.
--
-- WHY a source package instead of a checked-in submodule or binary: the
-- project ships no third-party sources, and the official release only
-- carries a macOS-arm64 librio.a. xmake builds the library once per machine
-- into its package store; every platform links the same version and the
-- repository stays free of Rust sources and static archives.
--
-- Build prerequisite (README): cargo/rustup on PATH. The tag pins its own
-- rustc through rust-toolchain.toml, which rustup installs on first use.
-- --no-default-features --features pty drops the image-decode stack
-- (kitty/sixel), which this editor does not render in stage 15.
package("librio")
    set_homepage("https://github.com/raphamorim/rio")
    set_description("Embeddable terminal core: PTY, VT parser and C render-state API")
    set_license("MIT")

    add_urls("https://github.com/raphamorim/rio/archive/refs/tags/v$(version).tar.gz")
    add_versions("0.5.32",
        "04e276bc5613a79cb2826a7fe5439c6a6b4bde8560bfd674d79beb5de61a75ac")

    on_install(function (package)
        -- The extracted archive keeps its top directory (rio-<version>/);
        -- xmake's working directory is not specified across versions, so
        -- locate the workspace root explicitly.
        local srcdir = os.curdir()
        if not os.isfile(path.join(srcdir, "Cargo.toml")) then
            for _, dir in ipairs(os.dirs("rio-*")) do
                if os.isfile(path.join(dir, "Cargo.toml")) then
                    srcdir = path.absolute(dir)
                    break
                end
            end
        end
        assert(os.isfile(path.join(srcdir, "Cargo.toml")),
               "librio: Cargo.toml not found in the extracted source")

        -- A stripped release archive keeps the package store small (the
        -- default build carries Rust debuginfo: 126 MB vs 48 MB).
        os.setenv("CARGO_PROFILE_RELEASE_DEBUG", "false")
        os.setenv("CARGO_PROFILE_RELEASE_STRIP", "symbols")
        -- --locked: the tag's Cargo.lock is the manifest of record.
        os.execv("cargo", {
            "build", "-p", "librio", "--release", "--locked",
            "--no-default-features", "--features", "pty",
        }, {curdir = srcdir})

        -- rustc names a staticlib lib<crate>.a on Unix and <crate>.lib on
        -- MSVC; be tolerant rather than encoding the convention twice.
        local cands = is_plat("windows")
            and {"librio.lib", "liblibrio.lib"}
            or {"liblibrio.a", "librio.a"}
        local built
        for _, name in ipairs(cands) do
            local candidate = path.join(srcdir, "target", "release", name)
            if os.isfile(candidate) then
                built = candidate
                break
            end
        end
        assert(built, "librio: built static library not found under target/release")
        os.cp(built, package:installdir("lib"))
        os.cp(path.join(srcdir, "librio", "include", "librio.h"),
              package:installdir("include"))
    end)

    on_load(function (package)
        -- Package attributes are resolved RELATIVE to the install dir; an
        -- absolute path would be joined onto it (the doubled-path bug).
        package:add("includedirs", "include")
        package:add("linkdirs", "lib")
        package:add("links", "librio")
        -- Rust's staticlib expects the platform's system libraries; librio's
        -- own build links them into an executable, a static consumer must
        -- repeat them (the smoke test needed pthread/dl/m on Linux).
        if is_plat("linux") then
            package:add("syslinks", "pthread", "dl", "m")
        elseif is_plat("macosx") then
            package:add("syslinks", "pthread")
        elseif is_plat("windows") then
            package:add("syslinks", "ws2_32", "userenv", "ntdll", "dbghelp",
                        "advapi32", "bcrypt")
        end
    end)
package_end()
