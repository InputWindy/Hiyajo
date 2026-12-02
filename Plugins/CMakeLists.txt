# The ENGINE-MECHANISM plugins. Every one of them is zero-app-assumption:
#   Common/    Paths, Name, Config, Log   (infrastructure services)
#   Platform/  the OS surface (window / input / message pump)
#   Math/      header-only vector / matrix math (INTERFACE)
#   ECS/       the multi-instance ECS data container (NO world / system / phase concept)
#   Asset/     the FORMAT-FREE asynchronous asset mechanism (bytes + caller codec + catalog)
#   RHI/       the Vulkan device (no engine type above it)
#   Render/    the FLAT RDG + named persistent targets + factory/PSO mechanism (no topology)
#   UI/        the declarative component-tree registry (cannot draw)
#   Script/    the language-AGNOSTIC scripting host (zero Lua, zero sol2, zero third-party)
#   LuaScript/ the Lua backend for Script (ANONYMOUS; the only target that sees Lua 5.4 + sol2)
#
# Nothing concrete lives here: standard assets, the 3D render kit, components, the scene mirror, the UI
# translator and the whole editor suite are project-side and live under
# `MahoV2/Projects/DefaultGame/Plugins/`.
#
# Order matters only for `target_link_libraries` forward references: a plugin that names another
# plugin's header-only `*.Interfaces` target in its INTERFACE_DEPS / PRIVATE_DEPS must be configured
# AFTER that target exists. Nothing here changes the runtime install order -- that is
# `StartupModules` + each module's own `Dependencies` array.
add_subdirectory(Common)
add_subdirectory(Platform)
add_subdirectory(Math)
add_subdirectory(ECS)
add_subdirectory(RHI)
# `Asset` is format-free and links NO Math: it is configured before `Render`, whose `.Interfaces`
# target is then a pure include path as well.
add_subdirectory(Asset)
add_subdirectory(Render)
add_subdirectory(UI)
# `Script` is the language-agnostic host; `LuaScript` is a backend of it and therefore names
# `Script.Interfaces` in its PRIVATE_DEPS -- so it MUST be configured after `Script` exists.
# The build order has nothing to do with the RUNTIME install order (that is each module's own
# `Dependencies` array: `LuaScript -> Script -> Log`).
add_subdirectory(Script)
add_subdirectory(LuaScript)