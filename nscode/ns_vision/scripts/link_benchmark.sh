#!/bin/sh
# Run inside the Windows builder, in a private copy of the SDK.
set -eu
root=/work/home/.ns
obj=bin/vision-dx12
scripts=nscode/ns_vision/scripts
mkdir -p "$obj"
wineserver -p=120 || true
flags="/nologo /TC /std:c11 /experimental:c11atomics /O2 /MD /GS- /DNS_WIN /D_CRT_SECURE_NO_WARNINGS /Iinclude /Iinclude/asm /Iinclude/os /Ibin /Ilib/include /Ilib/src"
cl $flags /c /DNS_PORTABLE_APP=vision /Fo"$obj/" scripts/ns_tool_launcher_win.c
link /nologo /OUT:"$obj/ns.exe" /SUBSYSTEM:CONSOLE /NODEFAULTLIB:vcruntime.lib /NODEFAULTLIB:vcruntime_1.lib \
    "$obj/ns_tool_launcher_win.obj" msvcrt.lib libvcruntime.lib ucrt.lib kernel32.lib
cl $flags "$scripts/dx12_metadata.c" /Fo"$obj/" /Febin/metadata.exe /link \
    bin/msvc-obj/lib/gpu.obj bin/msvc-obj/view.imp.lib d3d12.lib dxgi.lib d3dcompiler.lib gdi32.lib user32.lib
python3 "$scripts/bake_benchmark.py"
cl /I"$obj" $flags /c /DNS_DX12_BAKED /Fo"$obj/" \
    lib/src/gpu.dx12.c
lib /nologo /OUT:"$root/lib/libgpu.a" bin/msvc-obj/lib/gpu.obj "$obj/gpu.dx12.obj"
NS_SHADER_BUNDLE="$obj/vision.nsshdr" wine "$root/bin/ns.exe" build --force portable_vision
