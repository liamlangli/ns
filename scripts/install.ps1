# Install Nano Script into %USERPROFILE%\.ns.
#
#   irm https://liamlangli.com/ns/install.ps1 | iex
#
# Downloads the prebuilt Windows x86_64 release published beside this script,
# verifies its SHA-256, and adds %USERPROFILE%\.ns\bin to the user PATH.
#
# Environment:
#   NS_VERSION         release to install (default: the one named by latest)
#   NS_RELEASE_URL     where releases live (default: https://liamlangli.com/ns)
#   NS_FULL            set to 1 to also install the ns-tool apps
#   NS_NO_MODIFY_PATH  set to 1 to leave the user PATH alone

# Everything runs inside one script block, so a truncated download never runs
# a partial script.
& {
    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'
    # Windows PowerShell 5.1 may still default to TLS 1.0.
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    function Say($text) { Write-Host 'ns: ' -ForegroundColor Green -NoNewline; Write-Host $text }
    function Fail($text) { Write-Host 'ns: ' -ForegroundColor Red -NoNewline; Write-Host $text; throw $text }
    # The server sends these small text files as application/octet-stream,
    # which Invoke-RestMethod returns as bytes; read them back from disk.
    function Fetch-Text($url) {
        $file = [IO.Path]::GetTempFileName()
        try {
            Invoke-WebRequest -UseBasicParsing $url -OutFile $file
            return (Get-Content -Raw $file).Trim()
        } finally {
            Remove-Item -Force $file -ErrorAction SilentlyContinue
        }
    }

    # Download with the same bar install.sh draws: percent, size, speed and
    # eta. Invoke-WebRequest's own progress slows PowerShell 5.1 to a crawl, so
    # the response is streamed here and the bar drawn by hand.
    function Download($url, $path) {
        Add-Type -AssemblyName System.Net.Http
        $client = New-Object System.Net.Http.HttpClient
        try {
            $response = $client.GetAsync($url, [System.Net.Http.HttpCompletionOption]::ResponseHeadersRead).Result
            if (-not $response.IsSuccessStatusCode) { Fail "download failed: $url ($([int]$response.StatusCode))" }
            $total = $response.Content.Headers.ContentLength
            $source = $response.Content.ReadAsStreamAsync().Result
            $target = [IO.File]::Create($path)
            $draw = -not [Console]::IsErrorRedirected
            $clock = [Diagnostics.Stopwatch]::StartNew()
            $buffer = New-Object byte[] 65536
            $got = [long]0
            $last = -1.0
            try {
                while (($read = $source.Read($buffer, 0, $buffer.Length)) -gt 0) {
                    $target.Write($buffer, 0, $read)
                    $got += $read
                    if ($draw -and $clock.Elapsed.TotalSeconds - $last -ge 0.2) {
                        Draw-Progress $got $total $clock.Elapsed.TotalSeconds $false
                        $last = $clock.Elapsed.TotalSeconds
                    }
                }
            } finally {
                $target.Dispose()
                $source.Dispose()
            }
            if ($draw) {
                Draw-Progress $got $total $clock.Elapsed.TotalSeconds $true
                [Console]::Error.WriteLine()
            }
        } finally {
            $client.Dispose()
        }
    }
    function Clock($seconds) {
        $s = [int][Math]::Round($seconds)
        if ($s -ge 60) { return '{0}m{1:00}s' -f [int][Math]::Floor($s / 60), ($s % 60) }
        return "${s}s"
    }
    function Draw-Progress($got, $total, $seconds, $done) {
        $mb = 1048576.0
        $rate = if ($seconds -gt 0) { $got / $seconds } else { 0 }
        $speed = if ($rate -gt 0) { '{0:0.0} MB/s' -f ($rate / $mb) } else { '-- MB/s' }
        $tail = if ($done) { 'in ' + (Clock $seconds) }
                elseif ($seconds -ge 1 -and $rate -gt 0 -and $total) { 'eta ' + (Clock (($total - $got) / $rate)) }
                else { 'eta --' }
        if ($total) {
            $part = [Math]::Min(1.0, $got / $total)
            $fill = [int][Math]::Floor($part * 24)
            $bar = ('#' * $fill) + ('-' * (24 - $fill))
            $line = '  [{0}] {1,3}%  {2:0.0}/{3:0.0} MB  {4}  {5}   ' -f $bar, [int]($part * 100), ($got / $mb), ($total / $mb), $speed, $tail
        } else {
            $line = '  {0:0.0} MB  {1}  {2}   ' -f ($got / $mb), $speed, $tail
        }
        [Console]::Error.Write("`r$line")
    }

    $base = if ($env:NS_RELEASE_URL) { $env:NS_RELEASE_URL.TrimEnd('/') } else { 'https://liamlangli.com/ns' }
    $root = if ($env:NS_ROOT) { $env:NS_ROOT } else { Join-Path $HOME '.ns' }
    $platform = 'windows-x86_64'

    $onWindows = $env:OS -eq 'Windows_NT'
    if ($onWindows) {
        $arch = $env:PROCESSOR_ARCHITEW6432
        if (-not $arch) { $arch = $env:PROCESSOR_ARCHITECTURE }
        if ($arch -eq 'ARM64') { Say 'ARM64 Windows runs the x86_64 build under emulation' }
        elseif ($arch -ne 'AMD64') { Fail "unsupported architecture $arch; ns needs 64-bit Windows" }
    }

    $version = $env:NS_VERSION
    if (-not $version) { $version = Fetch-Text "$base/latest" }
    if (-not $version) { Fail 'no release version published' }

    $archive = "ns-core-$platform.zip"
    $work = Join-Path ([IO.Path]::GetTempPath()) ("ns-install-" + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $work | Out-Null
    try {
        Say "downloading $version for $platform"
        $zip = Join-Path $work $archive
        Download "$base/$version/$archive" $zip
        $expected = ((Fetch-Text "$base/$version/$archive.sha256") -split '\s+')[0]
        $actual = (Get-FileHash -Algorithm SHA256 $zip).Hash
        Say 'verifying checksum'
        if ($expected.ToLower() -ne $actual.ToLower()) { Fail "checksum mismatch for $archive" }

        Say 'unpacking'
        $stage = Join-Path $work 'stage'
        # Expand-Archive differs between PowerShell 5.1 and 7; .NET does not.
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [IO.Compression.ZipFile]::ExtractToDirectory($zip, $stage)
        if (-not (Test-Path (Join-Path $stage 'bin/ns.exe'))) { Fail 'archive has no bin\ns.exe' }
        if ($env:NS_FULL -eq '1') {
            $toolName = "ns-tool-$platform.zip"
            Say 'downloading tools'
            $toolZip = Join-Path $work $toolName
            Download "$base/$version/$toolName" $toolZip
            $toolExpected = ((Fetch-Text "$base/$version/$toolName.sha256") -split '\s+')[0]
            $toolActual = (Get-FileHash -Algorithm SHA256 $toolZip).Hash
            if ($toolExpected.ToLower() -ne $toolActual.ToLower()) { Fail "checksum mismatch for $toolName" }
            $toolStage = Join-Path $work 'tool'
            New-Item -ItemType Directory -Path $toolStage | Out-Null
            [IO.Compression.ZipFile]::ExtractToDirectory($toolZip, $toolStage)
            foreach ($dirName in @('bin', 'lib', 'ref', 'share')) {
                $fromDir = Join-Path $toolStage $dirName
                if (-not (Test-Path $fromDir)) { continue }
                $toDir = Join-Path $stage $dirName
                New-Item -ItemType Directory -Force -Path $toDir | Out-Null
                Get-ChildItem -Path $fromDir -Force | ForEach-Object {
                    Copy-Item -Path $_.FullName -Destination (Join-Path $toDir $_.Name) -Recurse -Force
                }
            }
        }
        New-Item -ItemType Directory -Force -Path $root | Out-Null

        Get-ChildItem -Path $root -Filter '.upgrade-trash-*' -Force -ErrorAction SilentlyContinue | ForEach-Object {
            Remove-Item -Recurse -Force $_.FullName -ErrorAction SilentlyContinue
        }

        foreach ($dir in @('lib', 'ref', 'share')) {
            $srcDir = Join-Path $stage $dir
            if (Test-Path $srcDir) {
                $dstDir = Join-Path $root $dir
                if (Test-Path $dstDir) { Remove-Item -Recurse -Force $dstDir }
                Copy-Item -Path $srcDir -Destination $dstDir -Recurse -Force
            }
        }

        $srcBin = Join-Path $stage 'bin'
        $dstBin = Join-Path $root 'bin'
        New-Item -ItemType Directory -Force -Path $dstBin | Out-Null
        $trash = Join-Path $root ('.upgrade-trash-' + [Guid]::NewGuid().ToString('N'))
        $stageNames = @{}
        Get-ChildItem -Path $srcBin -Force | ForEach-Object { $stageNames[$_.Name] = $true }
        Get-ChildItem -Path $dstBin -Force | ForEach-Object {
            if (-not $stageNames.ContainsKey($_.Name)) {
                try {
                    Remove-Item -Recurse -Force $_.FullName -ErrorAction Stop
                } catch {
                    New-Item -ItemType Directory -Force -Path $trash | Out-Null
                    Move-Item -Force $_.FullName (Join-Path $trash $_.Name)
                }
            }
        }
        Get-ChildItem -Path $srcBin -Force | ForEach-Object {
            $dstItem = Join-Path $dstBin $_.Name
            if (Test-Path $dstItem) {
                try {
                    Remove-Item -Recurse -Force $dstItem -ErrorAction Stop
                } catch {
                    New-Item -ItemType Directory -Force -Path $trash | Out-Null
                    Move-Item -Force $dstItem (Join-Path $trash $_.Name)
                }
            }
            Copy-Item -Path $_.FullName -Destination $dstItem -Recurse -Force
        }
        Set-Content -Path (Join-Path $root 'VERSION') -Value $version -Encoding Ascii
        if (Test-Path $trash) {
            Remove-Item -Recurse -Force $trash -ErrorAction SilentlyContinue
        }
    } finally {
        Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
    }

    $bin = Join-Path $root 'bin'
    if ($onWindows) {
        if ((Test-Path (Join-Path $root 'lib/win64/ns_win_crt.lib')) -and (Test-Path (Join-Path $root 'share/llvm'))) {
            Fail 'obsolete share/llvm remains after SDK replacement'
        }
        & (Join-Path $bin 'ns.exe') --version | Out-Null
        if ($LASTEXITCODE -ne 0) { Fail 'installed ns.exe does not run' }
    }
    Say "installed $version into $root"

    if ($onWindows) {
        $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
        $entries = if ($userPath) { $userPath -split ';' } else { @() }
        if ($entries -notcontains $bin) {
            if ($env:NS_NO_MODIFY_PATH -eq '1') {
                Say "add $bin to PATH to run ns"
            } else {
                $joined = (@($bin) + ($entries | Where-Object { $_ })) -join ';'
                [Environment]::SetEnvironmentVariable('Path', $joined, 'User')
                Say "added $bin to the user PATH; open a new terminal to use it"
            }
        }
        if (($env:Path -split ';') -notcontains $bin) { $env:Path = "$bin;$env:Path" }
    }
    Say 'get started: ns create hello; cd hello; ns run'
}
