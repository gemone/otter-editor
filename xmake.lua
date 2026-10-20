add_rules("mode.debug", "mode.release")

target("otter-editor")
    set_kind("binary")
    add_files("src/*.cpp")

