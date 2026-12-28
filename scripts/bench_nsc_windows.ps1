# Run from the app directory. Each sample starts a fresh compiler process.
param(
    [string]$Target = 'native',
    [ValidateRange(1, 100)] [int]$Repeats = 7,
    [string]$Nsc = (Join-Path (Split-Path -Parent $PSScriptRoot) 'bin\nsc.exe')
)
$ErrorActionPreference = 'Stop'
if ($Nsc -match '[\\/]') {
    $tool = (Get-Item -LiteralPath $Nsc).FullName
} else {
    $tool = (Get-Command $Nsc -CommandType Application | Select-Object -First 1).Source
}
$work = Join-Path ([IO.Path]::GetTempPath()) ('nsc-' + [Guid]::NewGuid().ToString('N'))
$output = Join-Path $work 'image.nsc'
$savedTimings = $env:NSC_TIMINGS
$culture = [Globalization.CultureInfo]::InvariantCulture

function Measure-NscBuild([string]$Mode) {
    $lines = & $tool build --standalone --target $Target "--$Mode" --force -o $output
    if ($LASTEXITCODE -ne 0) { throw ($lines -join [Environment]::NewLine) }
    $summary = $lines -match '^nsc build '
    if ($Mode -eq 'gpu' -and -not ($summary -match 'gpu=true .*dispatched=[1-9]')) {
        throw "No GPU dispatch. $summary"
    }
    $match = [regex]::Match(($summary -join ' '), '\bwall=([0-9.]+)ms')
    if (!$match.Success) { throw "Missing build time. $summary" }
    $hash = (Get-FileHash -LiteralPath $output -Algorithm SHA256).Hash
    if ($reference -and $hash -ne $reference) { throw "Image mismatch in --$Mode" }
    return [double]::Parse($match.Groups[1].Value, $culture)
}

function Get-NscMedian([double[]]$Times) {
    $sorted = @($Times | Sort-Object)
    $mid = $sorted.Count -shr 1
    if ($sorted.Count % 2) { return $sorted[$mid] }
    return ($sorted[$mid - 1] + $sorted[$mid]) / 2
}

try {
    [void][IO.Directory]::CreateDirectory($work)
    $env:NSC_TIMINGS = '1'
    $reference = $null
    $firstCpu = Measure-NscBuild 'cpu'
    $reference = (Get-FileHash -LiteralPath $output -Algorithm SHA256).Hash
    $firstGpu = Measure-NscBuild 'gpu'
    'First build     CPU {0:F2} ms   GPU {1:F2} ms' -f $firstCpu, $firstGpu
    $times = @{ cpu = @(); gpu = @() }
    for ($i = 0; $i -lt $Repeats; $i++) {
        $order = if ($i % 2) { 'gpu', 'cpu' } else { 'cpu', 'gpu' }
        foreach ($mode in $order) { $times[$mode] += Measure-NscBuild $mode }
    }
    $cpu = Get-NscMedian $times.cpu
    $gpu = Get-NscMedian $times.gpu
    'Median of {0}     CPU {1:F2} ms   GPU {2:F2} ms   GPU/CPU {3:F2}x' -f $Repeats, $cpu, $gpu, ($gpu / $cpu)
    # Run verification last so its pipeline setup never warms the first sample.
    $env:NSC_TIMINGS = $null
    & $tool build --standalone --target $Target --verify --force -o $output
    if ($LASTEXITCODE -ne 0) { throw 'Verification failed' }
    if ((Get-FileHash -LiteralPath $output -Algorithm SHA256).Hash -ne $reference) {
        throw 'Verified image differs from the timed builds'
    }
} finally {
    $env:NSC_TIMINGS = $savedTimings
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}
