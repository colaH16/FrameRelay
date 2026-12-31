# Optional AC-160..164 runner. Starts exactly one local synthetic run or query.
# Counters are per process. A hardware driver can charge work to another PID.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('generate','raw','exact','verify','hevc422','hevc420','hevc420-8','vpl422','vpl420','vpl420-8')][string]$Mode,
    [ValidateSet('hdr','sdr')][string]$Color = 'hdr',
    [ValidateSet(10,180)][int]$Seconds = 10,
    [ValidateRange(0,31)][int]$Adapter = 0,
    [ValidateRange(0,100000)][int]$GoodputMbps = 0,
    [ValidateRange(0,100000)][int]$ReserveMbps = 0,
    [switch]$SampleGpu
)
$ErrorActionPreference = 'Stop'
$query = $Mode -like 'vpl*'
if (($query -or $Mode -eq 'hevc420-8') -and $Color -ne 'hdr') { throw 'This mode supports hdr only.' }
if ($query -and ($Seconds -ne 10 -or $GoodputMbps -or $ReserveMbps -or $SampleGpu)) {
    throw 'A capability query has no timed section. Use 10 seconds without rates or GPU sampling.'
}
$exe = Join-Path $PSScriptRoot 'FrameRelay.exe'
if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw 'Place this script beside the build 42 sender.' }
$arguments = @('--compression-test', $Mode.ToLowerInvariant(), $Color.ToLowerInvariant(), $Seconds, $Adapter)
if ($GoodputMbps -or $ReserveMbps) {
    if (!$ReserveMbps -or $ReserveMbps -ge $GoodputMbps * 0.70) { throw 'Supply a measured rate and a positive reserve under 70% of it.' }
    $arguments += @($GoodputMbps,$ReserveMbps)
}
$folder = New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot ('probe-' + [guid]::NewGuid().ToString('N')))
$report = Join-Path $folder.FullName 'frames.tsv'
$metrics = Join-Path $folder.FullName 'gpu.tsv'
$proc = New-Object System.Diagnostics.Process
$proc.StartInfo.FileName = $exe
$proc.StartInfo.Arguments = $arguments -join ' '
$proc.StartInfo.UseShellExecute = $false
$proc.StartInfo.CreateNoWindow = $true
$proc.StartInfo.RedirectStandardOutput = $true
if (!$proc.Start()) { throw 'Unable to start the compression probe.' }
$outputTask = $proc.StandardOutput.ReadToEndAsync()
$clock = [Diagnostics.Stopwatch]::StartNew()
$lines = New-Object 'System.Collections.Generic.List[string]'
$lines.Add("sample_ms" + [char]9 + "engine" + [char]9 + "node" + [char]9 + "percent" + [char]9 + "dedicated_bytes" + [char]9 + "shared_bytes")
# Optional diagnostics never control the encoder or change driver settings.
while (!$proc.WaitForExit(1000)) {
    if ($Mode -ne 'verify' -and $clock.Elapsed.TotalSeconds -gt ($Seconds + 30)) {
        throw 'No timely exit. Treat this run as incomplete. No other sender has been stopped.'
    }
    if (!$SampleGpu) { continue }
    $ms = $clock.ElapsedMilliseconds
    $pattern = 'pid_' + $proc.Id + '_'
    try {
        $all = @(Get-CimInstance -ClassName Win32_PerfFormattedData_GPUPerformanceCounters_GPUEngine -OperationTimeoutSec 3 |
            Where-Object { $_.Name.StartsWith($pattern) })
        if ($proc.HasExited) { break }
        foreach ($entry in $all) {
            if ($entry.Name -match '_eng_([0-9]+)_engtype_(3D|Copy|VideoEncode|Compute|VideoProcessing)$' -and $null -ne $entry.UtilizationPercentage) {
                $lines.Add((@($ms,$Matches[2],$Matches[1],$entry.UtilizationPercentage,'','') -join [char]9))
            }
        }
    } catch { $lines.Add((@($ms,'unavailable','','','','') -join [char]9)) }
    try {
        $mem = @(Get-CimInstance -ClassName Win32_PerfFormattedData_GPUPerformanceCounters_GPUProcessMemory -OperationTimeoutSec 3 |
            Where-Object { $_.Name.StartsWith($pattern) })
        if ($proc.HasExited) { break }
        foreach ($item in $mem) {
            $lines.Add((@($clock.ElapsedMilliseconds,'memory','','',$item.DedicatedUsage,$item.SharedUsage) -join [char]9))
        }
    } catch { $lines.Add((@($ms,'memory_unavailable','','','','') -join [char]9)) }
}
$proc.WaitForExit()
$code = $proc.ExitCode
$text = $outputTask.GetAwaiter().GetResult()
$proc.Dispose()
[IO.File]::WriteAllText($report,$text,[Text.Encoding]::ASCII)
if ($SampleGpu) { [IO.File]::WriteAllLines($metrics,$lines,[Text.Encoding]::ASCII) }
Write-Output $report
if ($query -or $Mode -like 'hevc*') {
    # The number of diagnostic lines varies. Show every header line, no frame rows.
    $text.Split([char]10) | Where-Object { $_.StartsWith('#') }
} else {
    Get-Content -LiteralPath $report -TotalCount 24
}
if ($code -ne 0) {
    if ($query) { throw ('Support not established. Read the status line. Exit code ' + $code) }
    throw ('Probe unsuccessful. Exit code ' + $code)
}
if (!$text.StartsWith("# fr41" + [char]9)) { throw 'Missing probe report.' }
if ($query) { Write-Warning 'Capability query only. Nothing was encoded, timed or checked for HDR output.' }
