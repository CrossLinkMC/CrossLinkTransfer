add_rules("mode.debug", "mode.release")

set_project("CrossLinkTransfer")
set_version("0.1.0")

option("crosslink_dir")
    set_default("../CrossLink")
    set_showmenu(true)
    set_description("Path to the CrossLink gateway source tree (headers + crosslink_core import library)")
option_end()

option("install_dir")
    set_default("")
    set_showmenu(true)
    set_description("Where to install the built plugin; defaults to <crosslink_dir>/plugins/CrossLinkTransfer")
option_end()

add_requires("nlohmann_json v3.12.0")

target("CrossLinkTransfer")
    set_kind("shared")
    set_languages("c++latest")
    set_exceptions("cxx")
    add_files("src/**.cpp")
    add_headerfiles("src/**.hpp")
    add_includedirs("src")
    add_packages("nlohmann_json")
    add_defines("NOMINMAX", "UNICODE", "_WIN32_WINNT=0x0A00")
    add_cxflags("/utf-8", "/Zc:preprocessor", "/bigobj", "/permissive-")
    set_runtimes("MD")
    set_symbols("debug")
    add_syslinks("ws2_32")
    on_load(function (target)
        -- The plugin is built against CrossLink's public headers and links its
        -- core import library; it never sees the vendored protocol library.
        local root = get_config("crosslink_dir") or "../CrossLink"
        if not os.isdir(path.join(root, "include")) then
            raise("cannot find CrossLink at '%s', pass --crosslink_dir=<path>", root)
        end
        local mode = is_mode("debug") and "debug" or "release"
        target:add("includedirs", path.join(root, "include"))
        target:add("linkdirs", path.join(root, "build/windows/x64", mode))
        target:add("links", "crosslink_core")
    end)
    after_build(function (target)
        local root = get_config("crosslink_dir") or "../CrossLink"
        local destination = get_config("install_dir")
        if destination == nil or destination == "" then
            destination = path.join(root, "plugins", target:name())
        end
        os.mkdir(destination)
        os.cp(target:targetfile(), destination)
        os.cp(path.join(os.projectdir(), "manifest.json"), destination)
        if os.isfile(path.join(os.projectdir(), "config.example.json")) then
            os.cp(path.join(os.projectdir(), "config.example.json"), destination)
        end
        if os.isfile(path.join(os.projectdir(), "README.md")) then
            os.cp(path.join(os.projectdir(), "README.md"), destination)
        end
        cprint("=> installed ${bright}%s${clear} to %s", target:name(), destination)
    end)
target_end()
