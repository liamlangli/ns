schema = "ns.mod/v2"
name = "compute_parity"
version = "0.1.0"
type = "cli"
source = "src"

[[targets]]
name = "vector_cpu"
entry = "cpu.ns"
target = "emu"
default = true
exclude = ["gpu_fixture.ns", "reduction_gpu.ns", "ml_gpu.ns"]

[[targets]]
name = "vector_metal"
entry = "metal.ns"
target = "exec"

[[targets]]
name = "vector_web"
entry = "web.ns"
type = "app"
target = "wasm"

[[targets]]
name = "reduction_cpu"
entry = "reduction_cpu.ns"
target = "eval"
exclude = ["gpu_fixture.ns", "reduction_gpu.ns", "ml_gpu.ns"]
