schema = "ns.mod/v2"
name = "ns-cook-run-test"
version = "0.1.0"
type = "app"
target = "exec"
source = "src"
entry = "main.ns"
assets = ["res"]
[cook.ios]
format = "astc_6x6"
max_size = 32
include = ["res/tex/*"]
exclude = ["res/tex/skip.png"]
[cook.macos]
format = "astc_4x4"
max_size = 0
srgb = true
include = ["res/tex/*"]
exclude = ["res/tex/skip.png"]
