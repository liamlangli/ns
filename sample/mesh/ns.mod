schema = "ns.mod/v2"
name = "gate_run"
version = "0.1.0"
type = "app"
source = "src"
description = "A 2–8 player checkpoint race using net_mesh."

[[targets]]
name = "gate_run"
entry = "main.ns"
target = "exec"
default = true
exclude = ["web/"]

[[targets]]
name = "wasm"
output = "gate_run"
entry = "web/web_main.ns"
target = "wasm"
shell = "index.html"
exclude = ["main.ns"]
