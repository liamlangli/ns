# First download only. Run the installer bundled in the verified core.
& {
    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    $base = if ($env:NS_RELEASE_URL) { $env:NS_RELEASE_URL.TrimEnd('/') } else { 'https://github.com/liamlangli/ns/releases' }
    $gh = $base -match '/releases$'
    $latestUrl = if ($gh) { "$base/latest/download/latest" } else { "$base/latest" }
    $dlBase = if ($gh) { "$base/download" } else { $base }
    $work = Join-Path ([IO.Path]::GetTempPath()) ("ns-bootstrap-" + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $work | Out-Null
    try {
        $version = $env:NS_VERSION
        if (-not $version) {
            Invoke-WebRequest -UseBasicParsing $latestUrl -OutFile "$work/latest"
            $version = (Get-Content "$work/latest" -Raw).Trim()
        }
        if ($version -notmatch '^[a-zA-Z0-9._+-]+$') { throw 'Invalid SDK version' }
        $url = "$dlBase/$version/ns-core-windows-x86_64.zip"
        Invoke-WebRequest -UseBasicParsing "$url.sha256" -OutFile "$work/hash"
        Invoke-WebRequest -UseBasicParsing $url -OutFile "$work/core.zip"
        $expected = ((Get-Content "$work/hash" -Raw) -split '\s+')[0]
        if ((Get-FileHash -Algorithm SHA256 "$work/core.zip").Hash -ne $expected) { throw 'SDK checksum mismatch' }
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [IO.Compression.ZipFile]::ExtractToDirectory("$work/core.zip", "$work/sdk")
        & "$work/sdk/bin/ns.exe" run --cpu "$work/sdk/share/install.ns" --bootstrap "$work/sdk" $version
        if ($LASTEXITCODE -ne 0) { throw 'SDK installer failed' }
    } finally {
        Remove-Item -Recurse -Force -LiteralPath $work
    }
}
