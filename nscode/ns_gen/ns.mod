schema = "ns.mod/v2"
name = "ns_gen"
display_name = "NS Gen"
version = "0.1.0"
type = "app"
icon = "icon.png"
description = "Parametric GNM character generator"
source = "src"
project_target = "native"
assets = ["assets", "icon.png", "LICENSE-GNM.txt", "LICENSE-UAL.txt"]

[[targets]]
name = "wasm"
output = "ns_gen"
entry = "web.ns"
target = "wasm"
shell = "index.html"
default = true
exclude = ["native_export.ns"]

[[targets]]
name = "native"
output = "ns_gen"
entry = "native.ns"
target = "exec"
exclude = ["web_export.ns"]
