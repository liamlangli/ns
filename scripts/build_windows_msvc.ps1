# Build and install Nanoscript on Windows using native MSVC (no MinGW/LLVM/MSYS2).
# Run from a Visual Studio x64 Native Tools / Developer PowerShell:
#   powershell -ExecutionPolicy Bypass -File scripts\build_windows_msvc.ps1
$ErrorActionPreference = 'Stop'

$repo = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $repo

$nsHome = if ($env:NS_HOME) { $env:NS_HOME } else { $HOME }
$installRoot = Join-Path $nsHome '.ns'
$version = $env:NS_VERSION
if (-not $version) {
    try { $version = (git describe --tags --always --dirty 2>$null).Trim() } catch { $version = 'dev' }
    if (-not $version) { $version = 'dev' }
}

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    throw 'cl.exe not found. Run from a Visual Studio x64 Native Tools Developer PowerShell.'
}
if (-not (Get-Command python -ErrorAction SilentlyContinue) -and -not (Get-Command python3 -ErrorAction SilentlyContinue)) {
    throw 'python is required for scripts\win_coff_tools.py.'
}
$python = if (Get-Command python -ErrorAction SilentlyContinue) { 'python' } else { 'python3' }

$sdkLibDirs = @()
if ($env:LIB) {
    foreach ($p in ($env:LIB -split ';')) {
        if ($p -and (Test-Path $p)) { $sdkLibDirs += $p }
    }
}
if ($sdkLibDirs.Count -eq 0) {
    throw 'LIB environment variable has no existing Windows SDK library directories.'
}

if (-not (Test-Path 'third_party\zlib\zlib.h')) {
    throw 'third_party\zlib missing. Download zlib into third_party\zlib (see scripts/download_zlib.sh).'
}

$objDir = 'bin\msvc-obj'
if (Test-Path $objDir) { Remove-Item -Recurse -Force $objDir }
New-Item -ItemType Directory -Force -Path 'bin\win64', "$objDir\core", "$objDir\lib", "$objDir\zlib", "$objDir\crt" | Out-Null

Set-Content -Path 'bin\ns_version.h' -Value "#define NS_VERSION_STRING `"$version`"" -Encoding Ascii
$agentsLines = Get-Content -Path 'AGENTS.md' | ForEach-Object {
    $esc = $_.Replace('\', '\\').Replace('"', '\"')
    "`"$esc\n`""
}
@('static const char ns_scaffold_agents_markdown[] =') + $agentsLines + @(';') | Set-Content -Path 'bin\ns_agents_md.h' -Encoding UTF8

$commonCflags = @('/nologo', '/TC', '/std:c11', '/experimental:c11atomics', '/O2', '/MD', '/GS-', '/GL-', '/EHs-c-', '/DNS_WIN', '/D_CRT_SECURE_NO_WARNINGS', '/W2')
$coreInc = @('/Iinclude', '/Iinclude\asm', '/Iinclude\os', '/Ibin')
$libInc = $coreInc + @('/Ilib\include', "/I$objDir\webp\src")
$zlibDefs = @('/DZ_PREFIX=1', '/Ithird_party\zlib')

function Invoke-Checked {
    param([string]$Exe, [string[]]$Args)
    & $Exe @Args
    if ($LASTEXITCODE -ne 0) { throw "$Exe failed with exit code $LASTEXITCODE" }
}

$webpSrcs = @(& $python 'scripts\prepare_windows_webp.py')
if ($LASTEXITCODE -ne 0) { throw 'WebP preparation failed' }
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + @("/I$objDir\webp", "/Fo$objDir\webp\") + $webpSrcs)
$webpObjs = Get-ChildItem "$objDir\webp\*.obj" | ForEach-Object { $_.FullName }

$zlibSrcs = Get-ChildItem 'third_party\zlib\*.c' | Where-Object { $_.Name -notlike 'gz*.c' } | ForEach-Object { $_.FullName }
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $zlibDefs + @("/Fo$objDir\zlib\") + $zlibSrcs)
$zlibObjs = Get-ChildItem "$objDir\zlib\*.obj" | ForEach-Object { $_.FullName }

$coreSrcs = @(
    'src\ns_fmt.c', 'src\ns_type.c', 'src\ns_profile.c',
    'src\ns_os.c', 'src\ns_token.c', 'src\ns_ast.c', 'src\ns_ast_stmt.c', 'src\ns_ast_expr.c', 'src\ns_ast_print.c',
    'src\ns_ssa.c', 'src\ns_cpu.c', 'src\ns_cpu_gen.c', 'src\ns_aarch.c', 'src\ns_macho.c',
    'src\ns_wasm.c', 'src\ns_amd64.c', 'src\ns_elf.c', 'src\ns_pe.c', 'src\ns_pe_link.c', 'src\ns_coff.c',
    'src\ns_win_ffi.c', 'src\ns_vm_parse.c', 'src\ns_vm_eval.c', 'src\ns_task.c', 'src\ns_vm_lib.c',
    'src\ns_vm_print.c', 'src\ns_shader.c', 'src\ns_wgsl.c', 'src\ns_lint.c', 'src\ns_project.c',
    'src\ns_build_cache.c', 'src\ns_project_xcode.c', 'src\ns_project_vs.c', 'src\ns_repl.c',
    'src\ns_def.c', 'src\ns_asm.c', 'src\ns.c'
)
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $coreInc + @("/Fo$objDir\core\") + $coreSrcs)
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $coreInc + @('/DNS_HOST_TOOL', "/Fo$objDir\core\ns_native_rt.obj", 'src\ns_native_rt.c'))

# Reuse the NS_HOST_TOOL object: Windows `ns build` links `libos.a` statically
# (which provides `ns_os.obj`), avoiding duplicate `ns_os_*` symbols.
Copy-Item "$objDir\core\ns_native_rt.obj" 'bin\ns_native_rt.o'
Invoke-Checked 'cl.exe' @('/c', '/nologo', '/TC', '/std:c11', '/O2', '/MD', '/GS-', '/GL-', '/Oi-', '/EHs-c-', '/DNS_WIN', '/D_CRT_SECURE_NO_WARNINGS', "/Fo$objDir\crt\ns_win_crt.obj", 'src\ns_win_crt.c')
Invoke-Checked 'ml64.exe' @('/nologo', '/c', "/Fo$objDir\crt\ns_win_chkstk.obj", 'src\ns_win_chkstk.asm')
Invoke-Checked 'lib.exe' @('/nologo', '/OUT:bin\win64\ns_win_crt.lib', "$objDir\crt\ns_win_crt.obj", "$objDir\crt\ns_win_chkstk.obj")

$coreObjs = Get-ChildItem "$objDir\core\*.obj" | ForEach-Object { $_.FullName }
Invoke-Checked 'link.exe' (@('/nologo', '/OUT:bin\ns.exe', '/SUBSYSTEM:CONSOLE', '/STACK:67108864',
    '/NODEFAULTLIB:vcruntime.lib', '/NODEFAULTLIB:vcruntime_1.lib') +
    $coreObjs +
    @('msvcrt.lib', 'libvcruntime.lib', 'ucrt.lib', 'ws2_32.lib', 'advapi32.lib', 'kernel32.lib', 'user32.lib', 'shell32.lib', 'ole32.lib'))

Invoke-Checked '.\bin\ns.exe' @('run', 'lib/shaders')

$modSrcs = @(
    'lib\src\io.c', 'lib\src\io.image.win.c', 'lib\src\os.c', 'lib\src\os.win.c',
    'lib\src\net.c', 'lib\src\http.c', 'lib\src\wasm_dev.c',
    'lib\src\view.c', 'lib\src\view.win.c', 'lib\src\gpu.c', 'lib\src\gpu.dx12.c',
    'lib\src\ui.c', 'lib\src\audio.stub.c', 'lib\src\desktop.stub.c', 'lib\src\scope.c'
)
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $libInc + @("/Fo$objDir\lib\") + $modSrcs)
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $libInc + $zlibDefs + @("/Fo$objDir\lib\compress.obj", 'lib\src\compress.c'))

function Build-Mod {
    param([string]$Name, [string[]]$ExpObjs, [string[]]$ExtraObjs, [string[]]$Libs, [string[]]$Excludes = @())
    $defFile = "$objDir\$Name.def"
    $defArgs = @('scripts\win_coff_tools.py', 'gen-def', $defFile)
    foreach ($ex in $Excludes) { $defArgs += @('--exclude-prefix', $ex) }
    $defArgs += $ExpObjs
    Invoke-Checked $python $defArgs
    $linkArgs = @('/nologo', '/DLL', "/OUT:bin\$Name.dll", "/IMPLIB:$objDir\$Name.imp.lib", "/DEF:$defFile",
        '/NODEFAULTLIB:vcruntime.lib', '/NODEFAULTLIB:vcruntime_1.lib') +
        $ExpObjs + $ExtraObjs + @('msvcrt.lib', 'libvcruntime.lib', 'ucrt.lib') + $Libs
    Invoke-Checked 'link.exe' $linkArgs
    $staticObjs = $ExpObjs + ($ExtraObjs | Where-Object { $_ -notlike '*.imp.lib' })
    Invoke-Checked 'lib.exe' (@('/nologo', "/OUT:bin\lib$Name.a") + $staticObjs)
}

Build-Mod 'io' @("$objDir\lib\io.obj", "$objDir\lib\io.image.win.obj") $webpObjs @('windowscodecs.lib', 'ole32.lib')
Build-Mod 'os' @("$objDir\lib\os.obj", "$objDir\lib\os.win.obj") @("$objDir\core\ns_os.obj", "$objDir\core\ns_type.obj") @('comdlg32.lib', 'shell32.lib', 'ole32.lib', 'user32.lib', 'advapi32.lib', 'ws2_32.lib')
Build-Mod 'net' @("$objDir\lib\net.obj") @() @('ws2_32.lib', 'bcrypt.lib')
Build-Mod 'http' @("$objDir\lib\http.obj") @("$objDir\net.imp.lib") @('ws2_32.lib')
Build-Mod 'wasm_dev' @("$objDir\lib\wasm_dev.obj") @() @('ws2_32.lib')
Build-Mod 'view' @("$objDir\lib\view.obj", "$objDir\lib\view.win.obj") @() @('user32.lib', 'gdi32.lib', 'xinput.lib', 'ole32.lib')
Build-Mod 'gpu' @("$objDir\lib\gpu.obj", "$objDir\lib\gpu.dx12.obj") @("$objDir\view.imp.lib") @('d3d12.lib', 'dxgi.lib', 'd3dcompiler.lib', 'gdi32.lib', 'user32.lib')
Build-Mod 'compress' @("$objDir\lib\compress.obj") $zlibObjs @() @('z_')
Build-Mod 'ui' @("$objDir\lib\ui.obj") @("$objDir\io.imp.lib", "$objDir\gpu.imp.lib", "$objDir\view.imp.lib", "$objDir\compress.imp.lib") @('user32.lib', 'gdi32.lib')
Build-Mod 'audio' @("$objDir\lib\audio.stub.obj") @() @()
Build-Mod 'desktop' @("$objDir\lib\desktop.stub.obj") @("$objDir\view.imp.lib") @()

$scopeRtObjs = @(
    "$objDir\core\ns_cpu.obj", "$objDir\core\ns_cpu_gen.obj", "$objDir\core\ns_ssa.obj",
    "$objDir\core\ns_ast.obj", "$objDir\core\ns_ast_stmt.obj", "$objDir\core\ns_ast_expr.obj", "$objDir\core\ns_ast_print.obj",
    "$objDir\core\ns_token.obj", "$objDir\core\ns_shader.obj", "$objDir\core\ns_wgsl.obj",
    "$objDir\core\ns_vm_parse.obj", "$objDir\core\ns_vm_eval.obj", "$objDir\core\ns_vm_lib.obj", "$objDir\core\ns_vm_print.obj",
    "$objDir\core\ns_task.obj", "$objDir\core\ns_type.obj", "$objDir\core\ns_os.obj", "$objDir\core\ns_profile.obj", "$objDir\core\ns_fmt.obj", "$objDir\core\ns_win_ffi.obj"
)
$scopeDef = "$objDir\scope.def"
Invoke-Checked $python @('scripts\win_coff_tools.py', 'gen-def', $scopeDef, "$objDir\lib\scope.obj")
Invoke-Checked 'link.exe' (@('/nologo', '/DLL', '/OUT:bin\scope.dll', "/IMPLIB:$objDir\scope.imp.lib", "/DEF:$scopeDef",
    '/NODEFAULTLIB:vcruntime.lib', '/NODEFAULTLIB:vcruntime_1.lib', "$objDir\lib\scope.obj") +
    $scopeRtObjs +
    @("$objDir\core\ns_native_rt.obj", "$objDir\view.imp.lib", "$objDir\gpu.imp.lib", "$objDir\ui.imp.lib", "$objDir\os.imp.lib",
      'msvcrt.lib', 'libvcruntime.lib', 'ucrt.lib', 'ws2_32.lib', 'advapi32.lib', 'kernel32.lib', 'user32.lib', 'shell32.lib'))
$scopeStaticRtObjs = $scopeRtObjs | Where-Object { $_ -notlike '*\ns_type.obj' -and $_ -notlike '*\ns_os.obj' }
Invoke-Checked 'lib.exe' (@('/nologo', '/OUT:bin\libscope.a', "$objDir\lib\scope.obj") + $scopeStaticRtObjs)

$impArgs = @('scripts\win_coff_tools.py', 'gen-imports', 'bin\win64\imports.txt')
foreach ($d in $sdkLibDirs) { $impArgs += @('--sdk-lib-dir', $d) }
$impArgs += @('--', 'bin\ns_native_rt.o', 'bin\win64\ns_win_crt.lib')
$impArgs += (Get-ChildItem 'bin\lib*.a' | ForEach-Object { $_.FullName })
Invoke-Checked $python $impArgs

Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + @("/Fo$objDir\ns_tool_launcher.obj", 'scripts\ns_tool_launcher_win.c'))
Invoke-Checked 'link.exe' @('/nologo', '/OUT:bin\nsc.exe', '/SUBSYSTEM:CONSOLE',
    '/NODEFAULTLIB:vcruntime.lib', '/NODEFAULTLIB:vcruntime_1.lib',
    "$objDir\ns_tool_launcher.obj", 'msvcrt.lib', 'libvcruntime.lib', 'ucrt.lib', 'kernel32.lib')
Copy-Item 'bin\nsc.exe' 'bin\ns_cook.exe'
Invoke-Checked '.\bin\ns.exe' @('build', '--force', '--exe', 'nsc', '-o', 'bin\.nsc.exe')
Invoke-Checked $python @('scripts\prepare_nsc_dx12.py')
Invoke-Checked '.\bin\ns.exe' @('build', '--force', '--exe', 'nscode\ns_cook', '-o', 'bin\.ns_cook.exe')

if (Test-Path $installRoot) { Remove-Item -Recurse -Force $installRoot }
New-Item -ItemType Directory -Force -Path "$installRoot\bin", "$installRoot\lib\win64", "$installRoot\ref", "$installRoot\share\nsc", "$installRoot\share\nscode\ns_cook", "$installRoot\share\licenses\zlib" | Out-Null
Copy-Item 'bin\ns.exe', 'bin\nsc.exe', 'bin\.nsc.exe', 'bin\ns_cook.exe', 'bin\.ns_cook.exe' "$installRoot\bin\"
if (Test-Path 'bin\.nsc.exe.dx12') { Copy-Item 'bin\.nsc.exe.dx12' "$installRoot\bin\" }
Copy-Item 'scripts\bench_nsc_windows.ps1' "$installRoot\bin\"
Copy-Item -Recurse 'nscode\ns_cook\ns.mod', 'nscode\ns_cook\src' "$installRoot\share\nscode\ns_cook\"
Copy-Item 'nsc\ns.mod', 'nsc\*.ns' "$installRoot\share\nsc\"
$nscCmd = (Get-Content -Raw 'scripts\nsc_launcher.cmd') -replace "`r?`n", "`r`n"
[System.IO.File]::WriteAllText("$installRoot\bin\nsc.cmd", $nscCmd, [System.Text.Encoding]::ASCII)
Set-Content -Path "$installRoot\VERSION" -Value $version -Encoding Ascii
Copy-Item 'lib\*.ns' "$installRoot\ref\"
Copy-Item -Recurse 'lib\wasm' "$installRoot\ref\"
Copy-Item -Recurse 'lib\assets' "$installRoot\ref\"
Copy-Item 'sample\ns.svg' "$installRoot\ref\ns.svg"
Copy-Item 'bin\ns_native_rt.o' "$installRoot\lib\ns_native_rt.o"
Copy-Item 'bin\win64\ns_win_crt.lib' "$installRoot\lib\win64\ns_win_crt.lib"
Copy-Item 'bin\win64\imports.txt' "$installRoot\lib\win64\imports.txt"
Copy-Item 'bin\*.dll', 'bin\lib*.a' "$installRoot\lib\"
Copy-Item 'third_party\zlib\LICENSE' "$installRoot\share\licenses\zlib\LICENSE"
New-Item -ItemType Directory -Force -Path "$installRoot\share\licenses\libwebp" | Out-Null
foreach ($notice in 'COPYING', 'PATENTS', 'AUTHORS') {
    Copy-Item "$objDir\webp\$notice" "$installRoot\share\licenses\libwebp\"
}

Write-Host "Installed Nanoscript ($version) into $installRoot"
