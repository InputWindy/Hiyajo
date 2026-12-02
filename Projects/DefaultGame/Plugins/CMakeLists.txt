# Project-side plugins of `DefaultGame`.
#
# Order matters only for `target_link_libraries` forward references: a plugin that names another
# plugin's header-only `*.Interfaces` target must be configured AFTER that target exists. Nothing here
# changes the runtime install order -- that is `StartupModules` + each module's own `Dependencies`.
#
#   StandardAssets -> Asset + Math        (concrete types + stb/OBJ codecs)
#   Components     -> Math + RHI values   (header-only)
#   GameWorld      -> ECS + Asset + StandardAssets (+ optional RenderKit at RUNTIME)
#   SceneMirror    -> GameWorld + Components + Math + RHI values
#   RenderKit      -> Render + Asset + StandardAssets + RHI + Math
#   MeshFeature    -> Render + RenderKit + SceneMirror + RHI
#   UIFeature      -> UI + Render + RenderKit + RHI + Platform
add_subdirectory(StandardAssets)
add_subdirectory(Components)
add_subdirectory(GameWorld)
add_subdirectory(SceneMirror)
add_subdirectory(RenderKit)
add_subdirectory(MeshFeature)
add_subdirectory(UIFeature)

# The editor suite. Every target inside is `TYPE Editor`, so a `MAHO_TARGET_TYPE=Runtime` configure
# creates none of them and prints one `[Maho] Skipping Editor-only plugin` status line per plugin.
add_subdirectory(Editor)