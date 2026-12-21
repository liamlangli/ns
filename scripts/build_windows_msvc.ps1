# Build and install Nano Script on Windows using native MSVC (no MinGW/LLVM/MSYS2).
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
if (-not (Test-Path 'third_party\sqlite\sqlite3.c')) {
    throw 'third_party\sqlite missing. Download sqlite3 amalgamation into third_party\sqlite (see scripts/download_sqlite.sh).'
}

$objDir = 'bin\msvc-obj'
if (Test-Path $objDir) { Remove-Item -Recurse -Force $objDir }
New-Item -ItemType Directory -Force -Path 'bin\win64', "$objDir\core", "$objDir\lib", "$objDir\zlib", "$objDir\sqlite", "$objDir\crt" | Out-Null

Set-Content -Path 'bin\ns_version.h' -Value "#define NS_VERSION_STRING `"$version`"" -Encoding Ascii
$agentsLines = Get-Content -Path 'AGENTS.md' | ForEach-Object {
    $esc = $_.Replace('\', '\\').Replace('"', '\"')
    "`"$esc\n`""
}
@('static const char ns_scaffold_agents_markdown[] =') + $agentsLines + @(';') | Set-Content -Path 'bin\ns_agents_md.h' -Encoding UTF8

$commonCflags = @('/nologo', '/TC', '/std:c11', '/experimental:c11atomics', '/O2', '/MD', '/GS-', '/GL-', '/EHs-c-', '/DNS_WIN', '/D_CRT_SECURE_NO_WARNINGS', '/W2')
$coreInc = @('/Iinclude', '/Iinclude\asm', '/Iinclude\os', '/Ibin')
$libInc = $coreInc + @('/Ilib\include')
$zlibDefs = @('/DZ_PREFIX=1', '/Ithird_party\zlib')
$sqliteDefs = @('/DSQLITE_THREADSAFE=1', '/DSQLITE_OMIT_LOAD_EXTENSION=1', '/Ithird_party\sqlite')

function Invoke-Checked {
    param([string]$Exe, [string[]]$Args)
    & $Exe @Args
    if ($LASTEXITCODE -ne 0) { throw "$Exe failed with exit code $LASTEXITCODE" }
}

$zlibSrcs = Get-ChildItem 'third_party\zlib\*.c' | Where-Object { $_.Name -notlike 'gz*.c' } | ForEach-Object { $_.FullName }
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $zlibDefs + @("/Fo$objDir\zlib\") + $zlibSrcs)
$zlibObjs = Get-ChildItem "$objDir\zlib\*.obj" | ForEach-Object { $_.FullName }

$coreSrcs = @(
    'src\ns_fmt.c', 'src\ns_type.c', 'src\ns_profile.c', 'src\ns_profile_live.c', 'src\ns_profile_device.c',
    'src\ns_os.c', 'src\ns_token.c', 'src\ns_ast.c', 'src\ns_ast_stmt.c', 'src\ns_ast_expr.c', 'src\ns_ast_print.c',
    'src\ns_ssa.c', 'src\ns_cpu.c', 'src\ns_cpu_gen.c', 'src\ns_compile_gpu.c', 'src\ns_aarch.c', 'src\ns_macho.c',
    'src\ns_wasm.c', 'src\ns_amd64.c', 'src\ns_elf.c', 'src\ns_pe.c', 'src\ns_pe_link.c', 'src\ns_coff.c',
    'src\ns_win_ffi.c', 'src\ns_vm_parse.c', 'src\ns_vm_eval.c', 'src\ns_task.c', 'src\ns_vm_lib.c',
    'src\ns_vm_print.c', 'src\ns_shader.c', 'src\ns_wgsl.c', 'src\ns_lint.c', 'src\ns_project.c',
    'src\ns_build_cache.c', 'src\ns_project_xcode.c', 'src\ns_project_vs.c', 'src\ns_repl.c',
    'src\ns_def.c', 'src\ns_asm.c', 'src\ns_patch.c', 'src\ns.c'
)
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $coreInc + @("/Fo$objDir\core\") + $coreSrcs)
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $coreInc + @('/DNS_HOST_TOOL', "/Fo$objDir\core\ns_native_rt.obj", 'src\ns_native_rt.c'))
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $coreInc + $zlibDefs + @('/DNS_ZLIB', "/Fo$objDir\core\ns_appimage.obj", 'src\ns_appimage.c'))

Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $coreInc + @('/Fobin\ns_native_rt.o', 'src\ns_native_rt.c'))
Invoke-Checked 'cl.exe' @('/c', '/nologo', '/TC', '/std:c11', '/O2', '/MD', '/GS-', '/GL-', '/Oi-', '/EHs-c-', '/DNS_WIN', '/D_CRT_SECURE_NO_WARNINGS', "/Fo$objDir\crt\ns_win_crt.obj", 'src\ns_win_crt.c')
Invoke-Checked 'ml64.exe' @('/nologo', '/c', "/Fo$objDir\crt\ns_win_chkstk.obj", 'src\ns_win_chkstk.asm')
Invoke-Checked 'lib.exe' @('/nologo', '/OUT:bin\win64\ns_win_crt.lib', "$objDir\crt\ns_win_crt.obj", "$objDir\crt\ns_win_chkstk.obj")

$coreObjs = Get-ChildItem "$objDir\core\*.obj" | ForEach-Object { $_.FullName }
Invoke-Checked 'link.exe' (@('/nologo', '/OUT:bin\ns.exe', '/SUBSYSTEM:CONSOLE', '/STACK:67108864',
    '/NODEFAULTLIB:vcruntime.lib', '/NODEFAULTLIB:vcruntime_1.lib') +
    $coreObjs + $zlibObjs +
    @('msvcrt.lib', 'libvcruntime.lib', 'ucrt.lib', 'ws2_32.lib', 'advapi32.lib', 'kernel32.lib', 'user32.lib', 'shell32.lib'))

$modSrcs = @(
    'lib\src\io.c', 'lib\src\io.image.win.c', 'lib\src\os.c', 'lib\src\os.win.c',
    'lib\src\net.c', 'lib\src\http.c', 'lib\src\wasm_dev.c', 'lib\src\term.win.c',
    'lib\src\view.c', 'lib\src\view.win.c', 'lib\src\gpu.c', 'lib\src\gpu.dx12.c',
    'lib\src\ui.c', 'lib\src\audio.stub.c', 'lib\src\desktop.stub.c',
    'lib\src\storage.cache.c', 'lib\src\storage.json.c', 'lib\src\sono.c', 'lib\src\secure.c'
)
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $libInc + @("/Fo$objDir\lib\") + $modSrcs)
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $libInc + $zlibDefs + @("/Fo$objDir\lib\compress.obj", 'lib\src\compress.c'))
Invoke-Checked 'cl.exe' (@('/c') + $commonCflags + $libInc + $sqliteDefs + @("/Fo$objDir\lib\storage.db.obj", 'lib\src\storage.db.c'))
Invoke-Checked 'cl.exe' (@('/c', '/nologo', '/TC', '/O2', '/MD', '/GS-', '/GL-', '/EHs-c-', '/DNS_WIN', '/D_CRT_SECURE_NO_WARNINGS', '/w') + $sqliteDefs + @("/Fo$objDir\sqlite\sqlite3.obj", 'third_party\sqlite\sqlite3.c'))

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

Build-Mod 'io' @("$objDir\lib\io.obj", "$objDir\lib\io.image.win.obj") @() @('windowscodecs.lib', 'ole32.lib')
Build-Mod 'os' @("$objDir\lib\os.obj", "$objDir\lib\os.win.obj") @("$objDir\core\ns_os.obj", "$objDir\core\ns_type.obj") @('comdlg32.lib', 'shell32.lib', 'ole32.lib', 'user32.lib', 'advapi32.lib', 'ws2_32.lib')
Build-Mod 'net' @("$objDir\lib\net.obj") @() @('ws2_32.lib')
Build-Mod 'http' @("$objDir\lib\http.obj") @("$objDir\net.imp.lib") @('ws2_32.lib')
Build-Mod 'wasm_dev' @("$objDir\lib\wasm_dev.obj") @() @('ws2_32.lib')
Build-Mod 'term' @("$objDir\lib\term.win.obj") @() @('kernel32.lib')
Build-Mod 'view' @("$objDir\lib\view.obj", "$objDir\lib\view.win.obj") @() @('user32.lib', 'gdi32.lib', 'xinput.lib')
Build-Mod 'gpu' @("$objDir\lib\gpu.obj", "$objDir\lib\gpu.dx12.obj") @("$objDir\view.imp.lib") @('d3d12.lib', 'dxgi.lib', 'd3dcompiler.lib', 'gdi32.lib', 'user32.lib')
Build-Mod 'compress' @("$objDir\lib\compress.obj") $zlibObjs @() @('z_')
Build-Mod 'ui' @("$objDir\lib\ui.obj") @("$objDir\io.imp.lib", "$objDir\gpu.imp.lib", "$objDir\view.imp.lib", "$objDir\compress.imp.lib") @('user32.lib', 'gdi32.lib')
Build-Mod 'audio' @("$objDir\lib\audio.stub.obj") @() @()
Build-Mod 'desktop' @("$objDir\lib\desktop.stub.obj") @("$objDir\view.imp.lib") @()
Build-Mod 'storage' @("$objDir\lib\storage.db.obj", "$objDir\lib\storage.cache.obj", "$objDir\lib\storage.json.obj") @("$objDir\sqlite\sqlite3.obj") @('shell32.lib', 'ole32.lib', 'advapi32.lib') @('sqlite3_')
Build-Mod 'sono' @("$objDir\lib\sono.obj") @() @()
Build-Mod 'secure' @("$objDir\lib\secure.obj") @() @('secur32.lib', 'crypt32.lib', 'bcrypt.lib', 'advapi32.lib', 'ws2_32.lib')

$impArgs = @('scripts\win_coff_tools.py', 'gen-imports', 'bin\win64\imports.txt')
foreach ($d in $sdkLibDirs) { $impArgs += @('--sdk-lib-dir', $d) }
$impArgs += @('--', 'bin\ns_native_rt.o', 'bin\win64\ns_win_crt.lib')
$impArgs += (Get-ChildItem 'bin\lib*.a' | ForEach-Object { $_.FullName })
Invoke-Checked $python $impArgs

if (Test-Path $installRoot) { Remove-Item -Recurse -Force $installRoot }
New-Item -ItemType Directory -Force -Path "$installRoot\bin", "$installRoot\lib\win64", "$installRoot\ref", "$installRoot\share\nsc", "$installRoot\share\licenses\zlib" | Out-Null
Copy-Item 'bin\ns.exe' "$installRoot\bin\ns.exe"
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

Write-Host "Installed Nano Script ($version) into $installRoot"
