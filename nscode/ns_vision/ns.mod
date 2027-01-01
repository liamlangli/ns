schema = "ns.mod/v2"
name = "ns_vision"
display_name = "ns vision"
version = "0.1.0"
type = "app"
description = "A live desktop window dome and Nanoscript app runner, written in Nanoscript."
source = "src"
icon = "assets/ns_vision.png"
macos_icon = "icon_macos.png"
assets = ["assets", "demo"]

[[targets]]
name = "ns_vision"
entry = "main.ns"
target = "exec"
default = true
exclude = ["web/"]

[[targets]]
name = "wasm"
output = "liamlangli"
entry = "web/web_main.ns"
type = "app"
target = "wasm"
shell = "index.html"
exclude = ["app.ns", "benchmark.ns", "display_views.ns", "scene.ns", "environment.ns", "input.ns", "launcher.ns", "meadow_audio.ns", "render.ns", "scope/", "scope_bar.ns", "scope_panels.ns", "settings.ns", "shaders.ns", "state.ns", "storm_grass.ns", "storm_meadow.ns", "text.ns"]
