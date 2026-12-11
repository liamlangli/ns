schema = "ns.mod/v2"
name = "ns_trace"
display_name = "ns trace"
icon = "icon.png"
version = "0.1.0"
type = "app"
source = "src"
assets = ["assets"]

[[targets]]
name = "ns_trace"
entry = "main.ns"
icon = "icon.icns"
target = "exec"
default = true

[[targets]]
name = "ns_trace_web"
entry = "web.ns"
target = "wasm"
shell = "web/index.html"

[[targets]]
name = "ns_trace_bench"
entry = "bench.ns"
type = "cli"
target = "exec"
