# Optional AC-160..170 runner. Starts exactly one local synthetic run or query.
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
# Never pass a disabled request to an older sender placed beside this script.
if ($query) { throw 'query_disabled. oneVPL support is unconfirmed. No process was started.' }
$exe = Join-Path $PSScriptRoot 'FrameRelay.exe'
if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw 'Place this script beside the matching Windows sender.' }
$arguments = @('--compression-test', $Mode.ToLowerInvariant(), $Color.ToLowerInvariant(), $Seconds, $Adapter)
if ($fixed) { $arguments += @('--mft',$Candidate) }
if ($Pixels) { $arguments += '--pixels' }
if ($GoodputMbps -or $ReserveMbps) {
    if (!$ReserveMbps -or $ReserveMbps -ge $GoodputMbps * 0.70) { throw 'Supply a measured rate and a positive reserve under 70% of it.' }
    $arguments += @($GoodputMbps,$ReserveMbps)
}
# Fails if the directory exists. Nothing from an earlier run is reused.
$folder = New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot ('probe-' + [guid]::NewGuid().ToString('N')))
$report = Join-Path $folder.FullName 'frames.tsv'
$metrics = Join-Path $folder.FullName 'gpu.tsv'
$status = Join-Path $folder.FullName 'exit.tsv'
$tab = [string][char]9
$ascii = [Text.Encoding]::ASCII

# Every mode has an upper bound. Verify is unpaced and also decodes each frame.
$limitMs = 1000 * $(if ($Mode -eq 'verify') { 10 * $Seconds + 60 } else { $Seconds + 30 })
$stopAt = $limitMs

$failures = New-Object 'System.Collections.Generic.List[string]'
$errorTypes = New-Object 'System.Collections.Generic.List[string]'
# Saved evidence gets fixed names and exception types. Messages may hold paths.
function Add-Failure([string]$Name, $Problem) {
    if (!$failures.Contains($Name)) { $failures.Add($Name) }
    if ($Problem -is [Exception]) { $errorTypes.Add($Problem.GetBaseException().GetType().Name) }
}
function Save-File($Stream, [string]$Value, [string]$FailureName) {
    try {
        $data = $ascii.GetBytes($Value)
        $Stream.Write($data,0,$data.Length)
        $Stream.Flush()
    } catch { Add-Failure $FailureName $_.Exception }
    try { $Stream.Dispose() } catch { Add-Failure $FailureName $_.Exception }
}
# The child may have exited successfully before a truncated report was noticed.
# Only accept a complete result for the requested mode. HEVC can reorder frames.
function Test-CompleteReport([string]$Value) {
    if (!$Value.EndsWith("`n") -or !$Value.StartsWith("# fr41`t1`n",[StringComparison]::Ordinal)) { return $false }
    $rows = $Value.TrimEnd([char]10).Split([char]10)
    if ($rows -cnotcontains ("# mode`t" + $Mode.ToLowerInvariant()) -or
        $rows -cnotcontains ("# hdr`t" + [int]($Color -eq 'hdr')) -or
        $rows -cnotcontains ("# adapter`t" + $Adapter)) { return $false }
    if ($Mode -like 'hevc*' -and $rows -cnotcontains "# diagnostics_valid`t1") { return $false }
    if ($fixed -and $rows -cnotcontains "# selected_candidate`t$Candidate") { return $false }
    $noDrops = "# hevc_dropped`t0`t0`t0`t0`t0`t0"
    if ($Pixels) {
        if ($rows[-1] -cne $noDrops) { return $false }
        $bits = if ($Mode -eq 'hevc420-8') { 8 } else { 10 }
        $measured = @{}
        foreach ($row in $rows) {
            if (!$row.StartsWith("# pixel_error_", [StringComparison]::Ordinal)) { continue }
            if ($row -cnotmatch '^# pixel_error_(subsample|depth|conversion|codec)\t([0-4])\t([0-2])\t(8|10)\t[0-9]+\t[0-9]+\t-?[0-9]+(?:\t[0-9]+){5}$') { return $false }
            $depth = if ($Matches[1] -eq 'codec') { $bits } else { 10 }
            $key = $Matches[1] + $Matches[2] + $Matches[3]
            if ($measured.ContainsKey($key) -or [int]$Matches[4] -ne $depth) { return $false }
            $measured[$key] = $true
        }
        return ($measured.Count -eq 60 -and $rows -ccontains "# status`tpixels_measured" -and $rows -ccontains "# pixel_status`tok" -and
                $rows -ccontains "# pixel_probe`t1" -and $rows -ccontains "# pixel_quality`t-1")
    }
    $frames = 60 * $Seconds
    if ($rows -cnotcontains "# status`tok" -or $rows -cnotcontains "# rows_valid`t1" -or
        $rows -cnotcontains "# full_count_within_deadline`t1" -or $rows -cnotcontains "# frames`t$frames" -or
        $rows -cnotcontains "# seconds`t$Seconds") { return $false }
    $columns = "index`tscene`tbytes`tkey`tdue_us`tbegin_us`tdone_us"
    $start = [Array]::IndexOf($rows,$columns) + 1
    if (!$start -or ($rows.Length - $start) -ne $frames) { return $false }
    if ($Mode -like 'hevc*' -and $rows[$start - 2] -cne $noDrops) { return $false }
    $seen = [bool[]]::new($frames)
    for ($i = $start; $i -lt $rows.Length; $i++) {
        if ($rows[$i] -cnotmatch '^([0-9]{1,5})\t[0-4]\t[0-9]+\t[01](?:\t[0-9]+){3}$') { return $false }
        $index = [int]$Matches[1]
        if ($index -ge $frames -or $seen[$index]) { return $false }
        $seen[$index] = $true
    }
    return $true
}

# Dot-sourced. A failed copy must not leave the child blocked on a full pipe, so
# discard the rest and allow a short time for a natural exit and its exit code.
$checkCopies = {
    if ($copy.IsFaulted -and !$copyBad) {
        $copyBad = $true
        Add-Failure 'report_copy_failed' $copy.Exception
        $copy = $pipe.CopyToAsync([IO.Stream]::Null)
        $stopAt = [Math]::Min($limitMs, $clock.ElapsedMilliseconds + 2000)
    }
    if ($copy.IsCanceled -or $errorCopy.IsCanceled) { Add-Failure 'pipe_cancelled' }
    if ($errorCopy.IsFaulted -and !$errorBad) {
        $errorBad = $true
        # The fixed buffer throws this once it is full. Only the count is kept.
        if ($errorCopy.Exception.GetBaseException() -is [NotSupportedException]) { $errorTruncated = $true }
        else { Add-Failure 'stderr_pipe_failed' $errorCopy.Exception }
        $errorCopy = $errorPipe.CopyToAsync([IO.Stream]::Null)
    }
}

$proc = $null; $pipe = $null; $errorPipe = $null; $copy = $null; $errorCopy = $null
$reportFile = $null; $metricsFile = $null; $statusFile = $null
$copyBad = $false; $errorBad = $false; $errorTruncated = $false
$started = $false; $finished = $false; $exited = $false; $killed = $false; $timeout = $false
$code = $null
$text = ''
$errorBuffer = New-Object 'byte[]' 65536
$errorBytes = [IO.MemoryStream]::new($errorBuffer)
$clock = [Diagnostics.Stopwatch]::StartNew()
$lines = New-Object 'System.Collections.Generic.List[string]'
$lines.Add("sample_ms" + $tab + "engine" + $tab + "node" + $tab + "percent" + $tab + "dedicated_bytes" + $tab + "shared_bytes")
$stage = 'prepare'
try {
    # Open every result before starting the child. CreateNew never overwrites.
    $reportFile = [IO.FileStream]::new($report,[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::Read,1)
    $statusFile = [IO.FileStream]::new($status,[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::Read,1)
    if ($SampleGpu) {
        $metricsFile = [IO.FileStream]::new($metrics,[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::Read,1)
    }
    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo.FileName = $exe
    $proc.StartInfo.Arguments = $arguments -join ' '
    $proc.StartInfo.UseShellExecute = $false
    $proc.StartInfo.CreateNoWindow = $true
    $proc.StartInfo.RedirectStandardOutput = $true
    $proc.StartInfo.RedirectStandardError = $true
    $stage = 'start'
    $started = $proc.Start()
    if (!$started) { throw 'Unable to start the compression probe.' }
    $stage = 'run'
    $clock.Restart()
    # Both pipes drain in the background, independent of this loop. Report bytes
    # reach the file as they arrive, so a stopped child keeps its partial output.
    $pipe = $proc.StandardOutput.BaseStream
    $errorPipe = $proc.StandardError.BaseStream
    $copy = $pipe.CopyToAsync($reportFile)
    $errorCopy = $errorPipe.CopyToAsync($errorBytes)
    # Optional diagnostics never control the encoder or change driver settings.
    while (!$proc.WaitForExit([int][Math]::Max(0L,[Math]::Min(1000L, $stopAt - $clock.ElapsedMilliseconds)))) {
        . $checkCopies
        if ($clock.ElapsedMilliseconds -ge $stopAt) {
            if ($clock.ElapsedMilliseconds -ge $limitMs) { $timeout = $true; Add-Failure 'deadline_exceeded' }
            break
        }
        # Keep the two optional three-second CIM calls away from the deadline.
        if (!$SampleGpu -or $copyBad -or $stopAt - $clock.ElapsedMilliseconds -lt 6000) { continue }
        $ms = $clock.ElapsedMilliseconds
        $pattern = 'pid_' + $proc.Id + '_'
        try {
            $all = @(Get-CimInstance -ClassName Win32_PerfFormattedData_GPUPerformanceCounters_GPUEngine -OperationTimeoutSec 3 |
                Where-Object { $_.Name.StartsWith($pattern) })
            if ($proc.HasExited) { continue }
            foreach ($entry in $all) {
                if ($entry.Name -match '_eng_([0-9]+)_engtype_(3D|Copy|VideoEncode|Compute|VideoProcessing)$' -and $null -ne $entry.UtilizationPercentage) {
                    $lines.Add((@($ms,$Matches[2],$Matches[1],$entry.UtilizationPercentage,'','') -join $tab))
                }
            }
        } catch { $lines.Add((@($ms,'unavailable','','','','') -join $tab)) }
        if ($stopAt - $clock.ElapsedMilliseconds -lt 3000) { continue }
        try {
            $mem = @(Get-CimInstance -ClassName Win32_PerfFormattedData_GPUPerformanceCounters_GPUProcessMemory -OperationTimeoutSec 3 |
                Where-Object { $_.Name.StartsWith($pattern) })
            if ($proc.HasExited) { continue }
            foreach ($item in $mem) {
                $lines.Add((@($clock.ElapsedMilliseconds,'memory','','',$item.DedicatedUsage,$item.SharedUsage) -join $tab))
            }
        } catch { $lines.Add((@($ms,'memory_unavailable','','','','') -join $tab)) }
    }
    if (!$timeout -and $clock.ElapsedMilliseconds -ge $limitMs) {
        $timeout = $true
        Add-Failure 'deadline_exceeded'
    }
    $finished = $true
} catch {
    Add-Failure ($stage + '_failed') $_.Exception
} finally {
    # Also reached on Ctrl+C. Every wait below has a limit.
    if (!$finished -and !$failures.Count) { Add-Failure 'interrupted' }
    if ($started) {
        # Only this exact child. Never search for other senders by name or PID.
        $stopProblem = $null
        try {
            if (!$proc.WaitForExit(0)) {
                $proc.Kill()
                $killed = $true
            }
        } catch { $stopProblem = $_.Exception }
        try { $exited = $proc.WaitForExit(5000) } catch { $stopProblem = $_.Exception }
        if ($exited) {
            try { $code = $proc.ExitCode } catch { Add-Failure 'exit_code_unavailable' $_.Exception }
        } else { Add-Failure 'child_exit_unconfirmed' $stopProblem }

        if ($null -ne $copy -and $null -ne $errorCopy) {
            $drainUntil = $clock.ElapsedMilliseconds + 5000
            while ($true) {
                $ended = $copy.IsCompleted -and $errorCopy.IsCompleted
                try { . $checkCopies } catch { Add-Failure 'pipe_drain_failed' $_.Exception; break }
                if ($ended -and $copy.IsCompleted -and $errorCopy.IsCompleted) { break }
                if ($clock.ElapsedMilliseconds -ge $drainUntil) { break }
                [Threading.Thread]::Sleep(20)
            }
            # Closing a pipe under a pending read could block. Leave that one alone.
            if ($copy.IsFaulted -or $errorCopy.IsFaulted) { Add-Failure 'pipe_drain_failed' }
            if (!$copy.IsCompleted) { Add-Failure 'report_pipe_open' }
            else { try { $pipe.Dispose() } catch { Add-Failure 'pipe_close_failed' $_.Exception } }
            if (!$errorCopy.IsCompleted) { Add-Failure 'stderr_pipe_open' }
            else { try { $errorPipe.Dispose() } catch { Add-Failure 'pipe_close_failed' $_.Exception } }
        } else { Add-Failure 'pipes_not_read' }
    }
    if ($null -ne $proc) { try { $proc.Dispose() } catch { Add-Failure 'process_close_failed' $_.Exception } }
    if ($null -ne $reportFile) {
        try { $reportFile.Dispose() } catch { Add-Failure 'report_save_failed' $_.Exception }
    }
    if ($started) {
        try { if ([IO.FileInfo]::new($report).Length -gt 4194304) { Add-Failure 'report_oversize' }
            else { $text = [IO.File]::ReadAllText($report,$ascii) } } catch { Add-Failure 'report_read_failed' $_.Exception }
        $headed = $text.StartsWith('# fr41' + $tab,[StringComparison]::Ordinal)
        if ($exited -and !$killed -and $code -ne 0) { Add-Failure 'nonzero_exit' }
        if (!$headed) { Add-Failure 'report_missing' }
        elseif ($code -eq 0) {
            try {
                if (!(Test-CompleteReport $text)) { Add-Failure 'report_incomplete' }
            } catch { Add-Failure 'report_validation_failed' $_.Exception }
        }
    }
    if ($null -ne $metricsFile) {
        Save-File $metricsFile (($lines -join [Environment]::NewLine) + [Environment]::NewLine) 'gpu_save_failed'
    }
    $codeText = if ($null -eq $code) { 'unknown' } else { [string]$code }
    if ($null -ne $statusFile) {
        # The verdict comes last, so a cut-off file never reads as a pass.
        $summary = @(
            ('exit_code' + $tab + $codeText)
            ('deadline_exceeded' + $tab + [int]$timeout)
            ('stopped_by_runner' + $tab + [int]$killed)
            ('child_may_remain' + $tab + [int]($started -and !$exited))
            ('stderr_bytes' + $tab + $errorBytes.Position)
            ('stderr_truncated' + $tab + [int]$errorTruncated)
            ('failures' + $tab + ($failures -join ','))
            ('error_types' + $tab + ($errorTypes -join ','))
            ('result' + $tab + $(if ($failures.Count) { 'failed' } else { 'passed' }))
        ) -join [char]10
        Save-File $statusFile ($summary + [char]10) 'status_save_failed'
    }
}
if ($started) {
    Write-Output $report
    $shown = $text.TrimEnd([char]10).Split([char]10) | ForEach-Object { $_.TrimEnd([char]13) }
    # The number of diagnostic lines varies. Show every header line, no frame rows.
    if ($Mode -like 'hevc*') { $shown | Where-Object { $_.StartsWith('#') } }
    else { $shown | Select-Object -First 24 }
}
if ($failures.Count) {
    $message = 'Probe failed: ' + ($failures -join ', ') + '. Exit code ' + $codeText + '.'
    if ($started -and !$exited) { $message += ' The probe process may still be running. Check it before any other run.' }
    throw ($message + ' Do not continue this series. No other sender has been stopped.')
}
if ($Pixels) { Write-Warning 'One synthetic reconstruction. Visual quality is ungraded.' }
