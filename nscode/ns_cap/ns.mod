schema = "ns.mod/v2"
name = "ns_cap"
display_name = "NS Capture"
icon = "icon.png"
version = "0.1.0"
type = "app"
target = "exec"
orientation = ["portrait"]
source = "src"

[[targets]]
name = "ns_cap"
entry = "main.ns"
default = true

[[targets]]
name = "train"
entry = "train.ns"
type = "cli"
exclude = ["viewer_gpu.ns"]
