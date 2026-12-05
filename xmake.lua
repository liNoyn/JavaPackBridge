add_rules("mode.debug", "mode.release")

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")

-- Runs on the client (Bedrock for Windows). levibuildscript reads this value too (link target and manifest platform).
option("target_type")
    set_default("client")
    set_showmenu(true)
    set_values("client")
option_end()

-- Match the LeviLamina version to the one installed in the game.
add_requires("levilamina 26.60.0", {configs = {target_type = "client"}})
add_requires("levibuildscript")
-- Read Java pack zips and rotate PNGs (the conversion runs inside the mod).
add_requires("miniz", "stb")
-- The resource pack screen (Kiln's own window over the game, as in Tessera and ModMenuBE).
add_requires("imgui v1.91.9", {configs = {shared = false, win32 = true, dx11 = true, dx12 = true, freetype = false}})

if not has_config("vs_runtime") then
    set_runtimes("MD")
end

target("Kiln")
    add_rules("@levibuildscript/linkrule")
    add_rules("@levibuildscript/modpacker", {modVersion = "0.1.0"})
    if is_plat("windows") then
        add_defines("NOMINMAX", "UNICODE", "_HAS_CXX23=1")
        set_exceptions("none") -- do not clash with /EHa
        add_cxflags("/EHa", "/utf-8", "/W4", "/w44265", "/w44289", "/w44296", "/w45263", "/w44738", "/w45204")
        add_cxflags(
            "/EHs",
            "-Wno-microsoft-cast",
            "-Wno-invalid-offsetof",
            "-Wno-c++2b-extensions",
            "-Wno-microsoft-include",
            "-Wno-overloaded-virtual",
            "-Wno-ignored-qualifiers",
            "-Wno-missing-field-initializers",
            "-Wno-potentially-evaluated-expression",
            "-Wno-pragma-system-header-outside-header",
            {tools = {"clang_cl"}}
        )
        set_toolchains("clang-cl")
    end
    add_packages("levilamina", "miniz", "stb", "imgui")
    add_syslinks("shell32", "user32", "imm32", "d3d11", "d3d12", "dxgi") -- the pack screen's overlay and folder button
    set_kind("shared")
    set_languages("c++20")
    set_symbols("debug")
    add_headerfiles("src/**.h")
    add_files("src/**.cpp")
    add_includedirs("src", "third_party")
    -- Ship the Bedrock -> Java block state table (generated from Chunker, MIT) and its notice with the mod.
    after_build(function (target)
        local out = path.join(os.projectdir(), "bin", target:name())
        os.mkdir(out)
        os.cp(path.join(os.projectdir(), "data", "state_map.json"), out)
        os.cp(path.join(os.projectdir(), "data", "NOTICE.md"), path.join(out, "state_map.NOTICE.md"))
        os.cp(path.join(os.projectdir(), "data", "modmenu.json"), out)
    end)

-- Command that only converts (converts a Java pack without launching the game). Build with: xmake build jpbconv
target("jpbconv")
    set_default(false)
    set_kind("binary")
    set_languages("c++20")
    set_toolchains("clang-cl")
    add_defines("NOMINMAX", "UNICODE")
    add_cxflags("/utf-8", "/EHsc", {tools = {"clang_cl"}})
    add_packages("levilamina", "miniz", "stb")
    add_files("src/mod/Converter.cpp", "src/mod/Respackopts.cpp", "tools/jpbconv/main.cpp")
    add_includedirs("src")

-- Regression checks for cache updates, texture collisions and broken models, without launching the game.
target("jpbtests")
    set_default(false)
    set_kind("binary")
    set_languages("c++20")
    set_toolchains("clang-cl")
    add_defines("NOMINMAX", "UNICODE")
    add_cxflags("/utf-8", "/EHsc", {tools = {"clang_cl"}})
    add_packages("levilamina", "miniz", "stb")
    add_files("src/mod/Converter.cpp", "src/mod/Respackopts.cpp", "tools/tests/main.cpp")
    add_includedirs("src")
