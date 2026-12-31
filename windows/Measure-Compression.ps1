# Optional AC-160..168 runner. Starts exactly one local synthetic run or query.
# Counters are per process. A hardware driver can charge work to another PID.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('generate','raw','exact','verify','hevc422','hevc420','hevc420-8','vpl422','vpl420','vpl420-8')][string]$Mode,
    [ValidateSet('hdr','sdr')][string]$Color = 'hdr',
    [ValidateSet(10,180)][int]$Seconds = 10,
    [ValidateRange(0,31)][int]$Adapter = 0,
    [ValidateRange(0,100000)][int]$GoodputMbps = 0,
    [ValidateRange(0,100000)][int]$ReserveMbps = 0,
    [switch]$SampleGpu,
    [ValidateRange(0,31)][int]$Candidate,
    [switch]$Pixels
)
$ErrorActionPreference = 'Stop'
$query = $Mode -like 'vpl*'
if (($query -or $Mode -eq 'hevc420-8') -and $Color -ne 'hdr') { throw 'This mode supports hdr only.' }
if ($query -and ($Seconds -ne 10 -or $GoodputMbps -or $ReserveMbps -or $SampleGpu)) {
    throw 'A capability query has no timed section. Use 10 seconds without rates or GPU sampling.'
}
$fixed = $PSBoundParameters.ContainsKey('Candidate')
if ($fixed -and ($Mode -notin @('hevc420','hevc420-8') -or $Color -ne 'hdr')) {
    throw 'Only hevc420 and hevc420-8 in HDR support candidate selection.'
}
if ($Pixels -and (!$fixed -or $Seconds -ne 10 -or $GoodputMbps -or $ReserveMbps -or $SampleGpu)) {
    throw 'Use -Pixels with an explicit candidate, without duration, rates or GPU sampling.'
}
$exe = Join-Path $PSScriptRoot 'FrameRelay.exe'
if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw 'Place this script beside the build 43 sender.' }
$arguments = @('--compression-test', $Mode.ToLowerInvariant(), $Color.ToLowerInvariant(), $Seconds, $Adapter)
if ($fixed) { $arguments += @('--mft',$Candidate) }
if ($Pixels) { $arguments += '--pixels' }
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
$proc.StartInfo.RedirectStandardError = $query
if (!$proc.Start()) { throw 'Unable to start the compression probe.' }
$outputTask = $proc.StandardOutput.ReadToEndAsync()
# AC-167. Always drain the second pipe independently. A crashing child
# cannot finish its normal report, but all prior WriteFile calls survive.
if ($query) {
    $steps = Join-Path $folder.FullName 'steps.tsv'
    $markerBuffer = New-Object 'char[]' 2048
    $reader = $proc.StandardError
    $traceTask = $reader.ReadAsync($markerBuffer,0,$markerBuffer.Length)
    $partial = ''
    $count = 0
    $lastStage = 0
    $traceBad = $false
}
# Dot-sourced below to advance the same pending read. Retain complete marker
# lines only, even on timeouts. Do not write free-form library messages.
$drain = {
    for ($round = 0; $round -lt 8 -and $null -ne $traceTask -and $traceTask.IsCompleted; $round++) {
        $n = $traceTask.GetAwaiter().GetResult()
        if (!$n) { $traceTask = $null; break }
        $chunk = $partial + [string]::new($markerBuffer,0,$n)
        $traceTask = $reader.ReadAsync($markerBuffer,0,$markerBuffer.Length)
        $linesIn = $chunk.Split([char]10)
        $partial = $linesIn[-1]
        if ($partial.Length -gt 64) { $partial = '!'; $traceBad = $true }
        $batch = New-Object 'System.Collections.Generic.List[string]'
        for ($i = 0; $i -lt $linesIn.Length - 1; $i++) {
            if ($linesIn[$i] -notmatch '^([0-9]{1,5})\t([0-9]{1,2})\t-?[0-9]{1,10}\t[0-9]{1,19}\r?$') { continue }
            if ($count -ge 4096 -or [int]$Matches[1] -ne ($count + 1)) { $traceBad = $true; continue }
            $lastStage = [int]$Matches[2]
            $batch.Add($linesIn[$i].TrimEnd([char]13))
            $count++
        }
        if ($batch.Count) { [IO.File]::AppendAllLines($steps,$batch.ToArray(),[Text.Encoding]::ASCII) }
    }
}
$timeout = $false
$clock = [Diagnostics.Stopwatch]::StartNew()
$lines = New-Object 'System.Collections.Generic.List[string]'
$lines.Add("sample_ms" + [char]9 + "engine" + [char]9 + "node" + [char]9 + "percent" + [char]9 + "dedicated_bytes" + [char]9 + "shared_bytes")
# Optional diagnostics never control the encoder or change driver settings.
$interval = if ($query) { 25 } else { 1000 }
while (!$proc.WaitForExit($interval)) {
    if ($query) { . $drain }
    if ($Mode -ne 'verify' -and $clock.Elapsed.TotalSeconds -gt ($Seconds + 30)) {
        if (!($query -or $fixed)) {
            throw 'No timely exit. Treat this run as incomplete. No other sender has been stopped.'
        }
        # Only this exact child. Never search for other senders by name or PID.
        $timeout = $true
        try { $proc.Kill() } catch { if (!$proc.HasExited) { throw } }
        if (!$proc.WaitForExit(5000)) { throw 'Probe did not terminate. Stop here.' }
        break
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
$encoding = [Text.Encoding]::ASCII
if ($query) {
    $exitInfo = "exit_code" + [char]9 + $code + [char]10 + "deadline_exceeded" + [char]9 + [int]$timeout + [char]10
    [IO.File]::WriteAllText((Join-Path $folder.FullName 'exit.tsv'),$exitInfo,$encoding)
    $end = $clock.ElapsedMilliseconds + 5000
    while ($null -ne $traceTask -and $clock.ElapsedMilliseconds -lt $end) {
        if ($traceTask.Wait(50)) { . $drain }
    }
    if ($null -ne $traceTask -or $partial.Length -or $lastStage -ne 8) { $traceBad = $true }
}
if (!$outputTask.Wait(5000)) { throw 'Probe report pipe did not close. Stop here.' }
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
if ($timeout) { throw 'Probe timed out. Do not continue this series.' }
if ($code -ne 0) {
    if ($query) { throw ('Support not established. Read the status line. Exit code ' + $code) }
    throw ('Probe unsuccessful. Exit code ' + $code)
}
if (!$text.StartsWith("# fr41" + [char]9)) { throw 'Missing probe report.' }
if ($query -and $traceBad) { throw 'Missing query markers. Support unknown.' }
if ($Pixels) { Write-Warning 'One synthetic reconstruction. Visual quality is ungraded.' }
if ($query) { Write-Warning 'Capability query only. Nothing was encoded, timed or checked for HDR output.' }
