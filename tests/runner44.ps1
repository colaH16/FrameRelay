# AC-170, and the runner side of AC-169. Simulated children only.
# Run with: pwsh -NoProfile -File tests/runner44.ps1
# Each case uses a temporary copy of the runner. Failure injection edits that
# copy. The shipped script has no test switch.
$ErrorActionPreference = 'Stop'
$source = Join-Path (Split-Path -Parent $PSScriptRoot) 'windows/Measure-Compression.ps1'
$original = [IO.File]::ReadAllText($source)
$root = Join-Path ([IO.Path]::GetTempPath()) ('runner44 ' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($root)
$tab = [string][char]9
$control = $null
$script:number = 0

function Check($Condition, [string]$Message) { if (!$Condition) { throw ('CHECK failed: ' + $Message) } }

# Bounded on every path. The process and its children belong to this test.
function Start-Bounded([string]$File, [string[]]$Arguments, [int]$TimeoutMs, [string]$PidFile) {
    $info = [Diagnostics.ProcessStartInfo]::new($File)
    foreach ($item in $Arguments) { $info.ArgumentList.Add($item) }
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    # Windows PowerShell must not pick up the module path of PowerShell 7.
    if ([IO.Path]::GetFileName($File) -eq 'powershell.exe') { [void]$info.Environment.Remove('PSModulePath') }
    $run = [Diagnostics.Process]::Start($info)
    try {
        $out = $run.StandardOutput.ReadToEndAsync()
        $err = $run.StandardError.ReadToEndAsync()
        $ended = $run.WaitForExit($TimeoutMs)
        if (!$ended) { $run.Kill($true); [void]$run.WaitForExit(5000) }
        # Look for a surviving child first. On Windows it can hold these pipes.
        $survived = $false
        if ($PidFile -and (Test-Path -LiteralPath $PidFile)) {
            foreach ($id in [IO.File]::ReadAllLines($PidFile)) {
                $left = Get-Process -Id ([int]$id) -ErrorAction SilentlyContinue
                if ($left) { $survived = $true; $left.Dispose() }
            }
        }
        Check $ended ('process exceeded its test limit: ' + [IO.Path]::GetFileName($File))
        Check ([Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]@($out,$err),20000)) 'test pipes did not close'
        return [pscustomobject]@{ Code = $run.ExitCode; Out = $out.Result; Err = $err.Result; Survived = $survived }
    } finally { $run.Dispose() }
}

$unixChild = @'
#!/bin/sh
home=${0%/*}
printf '%s\n' "$$" >> "$home/pid.txt"
printf '%s' "$*" > "$home/args.txt"
flood() { awk 'BEGIN { for (i = 0; i < 20000; i++) printf "%d\tabcdefghijklmnopqrstuvwxyz0123456789\n", i }'; }
head() { printf '# fr41\t1\n# status\t%s\n' "$1"; }
read -r scenario < "$home/scenario.txt"
case "$scenario" in
  ok|cutpixels) cat "$home/output.txt"; exit 0 ;;
  short) head ok; exit 0 ;;
  long) flood >&2; cat "$home/output.txt"; exit 0 ;;
  longhang) head ok; flood; exec sleep 16 ;;
  hang) head partial; exec sleep 16 ;;
  failed) head encoder_failed; exit 7 ;;
  empty) exit 0 ;;
  holder) head ok; sleep 12 & exit 0 ;;
  control) exec sleep 900 ;;
esac
exit 99
'@
# Compiled with the .NET Framework compiler that is part of Windows. C# 5 only.
$windowsChild = @'
using System;
using System.Diagnostics;
using System.IO;
using System.Threading;
static class Child {
    static void Head(string status) { Console.Out.Write("# fr41\t1\n# status\t" + status + "\n"); }
    static void Flood(TextWriter to) {
        string chunk = new string('x', 8191) + "\n";
        for (int i = 0; i < 100; i++) to.Write(chunk);
    }
    static int Main(string[] args) {
        if (args.Length == 1 && args[0] == "hold") { Thread.Sleep(12000); return 0; }
        string home = AppDomain.CurrentDomain.BaseDirectory;
        File.AppendAllText(Path.Combine(home, "pid.txt"), Process.GetCurrentProcess().Id + "\n");
        File.WriteAllText(Path.Combine(home, "args.txt"), String.Join(" ", args));
        switch (File.ReadAllText(Path.Combine(home, "scenario.txt")).Trim()) {
            case "short": Head("ok"); return 0;
            case "cutpixels": case "ok": Console.Out.Write(File.ReadAllText(Path.Combine(home, "output.txt"))); return 0;
            case "long": Flood(Console.Error); Console.Out.Write(File.ReadAllText(Path.Combine(home, "output.txt"))); return 0;
            case "longhang": Head("ok"); Flood(Console.Out); Thread.Sleep(16000); return 0;
            case "hang": Head("partial"); Thread.Sleep(16000); return 0;
            case "failed": Head("encoder_failed"); return 7;
            case "empty": return 0;
            case "holder":
                Head("ok");
                ProcessStartInfo info = new ProcessStartInfo(Path.Combine(home, "FrameRelay.exe"), "hold");
                info.UseShellExecute = false;
                Process.Start(info);
                return 0;
            case "control": Thread.Sleep(900000); return 0;
        }
        return 99;
    }
}
'@

$childFile = Join-Path $root 'child.exe'
function New-Case([string]$Scenario) {
    $script:number++
    $folder = Join-Path $root ('case ' + $script:number)
    [void][IO.Directory]::CreateDirectory($folder)
    [IO.File]::Copy($childFile,(Join-Path $folder 'FrameRelay.exe'))
    if (!$IsWindows) {
        & /bin/chmod 755 (Join-Path $folder 'FrameRelay.exe')
        Check ($LASTEXITCODE -eq 0) 'chmod'
    }
    [IO.File]::WriteAllText((Join-Path $folder 'scenario.txt'),$Scenario + "`n")
    return $folder
}
# Each edit has to match exactly once, or the injected failure proves nothing.
function Write-Runner([string]$Folder, [hashtable]$Edits) {
    $body = $original
    foreach ($old in $Edits.Keys) {
        Check ([regex]::Matches($body,[regex]::Escape($old)).Count -eq 1) ('injection point: ' + $old)
        $body = $body.Replace($old,$Edits[$old])
    }
    [IO.File]::WriteAllText((Join-Path $Folder 'runner.ps1'),$body)
}
function Invoke-Case([string]$Engine, [string]$Folder, [string[]]$Options, [hashtable]$Edits = @{}) {
    $scenario = [IO.File]::ReadAllText((Join-Path $Folder 'scenario.txt')).Trim()
    [Console]::WriteLine(("{0} case {1} {2} {3}" -f [IO.Path]::GetFileName($Engine),$script:number,$scenario,($Options -join ' ')))
    Write-Runner $Folder $Edits
    $modeName = $Options[1]
    $base = "# fr41`t1`n# mode`t$modeName`n# hdr`t1`n# adapter`t0`n"
    if ($Options -contains '-Pixels') {
        $body = "# status`tpixels_measured`n# selected_candidate`t1`n# pixel_probe`t1`n# pixel_status`tok`n"
        foreach ($stage in 'subsample','depth','conversion','codec') {
            foreach ($i in 0..14) {
                $body += "# pixel_error_$stage`t$([Math]::Floor($i/3))`t$($i%3)`t10`t1`t0`t0`t0`t0`t0`t0`t0`n"
            }
        }
        $body += "# pixel_quality`t-1`n# diagnostics_valid`t1`n"
        if ((Get-Content -LiteralPath (Join-Path $Folder 'scenario.txt')) -ne 'cutpixels') {
            $body += "# hevc_dropped`t0`t0`t0`t0`t0`t0`n"
        }
    } else {
        $body = "# status`tok`n# seconds`t10`n# frames`t600`n# rows_valid`t1`n# full_count_within_deadline`t1`n"
        if ($modeName -eq 'raw') { $body += ("# data`t123456789`n" * 8000) }
        $body += "index`tscene`tbytes`tkey`tdue_us`tbegin_us`tdone_us`n"
        $body += ((0..599 | ForEach-Object { "$_`t0`t1`t0`t0`t1`t2`n" }) -join '')
    }
    [IO.File]::WriteAllText((Join-Path $Folder 'output.txt'),$base + $body)
    $pidFile = Join-Path $Folder 'pid.txt'
    $command = @('-NoProfile','-NonInteractive','-File',(Join-Path $Folder 'runner.ps1')) + $Options
    $result = Start-Bounded $Engine $command 60000 $pidFile
    $state = @{}
    $report = $null
    $probes = @(Get-ChildItem -LiteralPath $Folder -Directory -Filter 'probe-*')
    Check ($probes.Count -le 1) 'one probe directory at most'
    if ($probes.Count) {
        $file = Join-Path $probes[0].FullName 'exit.tsv'
        if (Test-Path -LiteralPath $file) {
            foreach ($line in [IO.File]::ReadAllLines($file)) {
                $pair = $line.Split([char]9)
                $state[$pair[0]] = $pair[1]
            }
        }
        $file = Join-Path $probes[0].FullName 'frames.tsv'
        if (Test-Path -LiteralPath $file) { $report = [IO.File]::ReadAllText($file) }
        Check (!(Test-Path -LiteralPath (Join-Path $probes[0].FullName 'steps.tsv'))) 'no invented stage file'
    }
    $launches = if (Test-Path -LiteralPath $pidFile) { [IO.File]::ReadAllLines($pidFile).Count } else { 0 }
    Check ($launches -le 1) 'no automatic retry'
    Check (!$control.HasExited) 'the unrelated FrameRelay.exe keeps running'
    # PowerShell wraps error text at varying widths. Compare without the layout.
    $all = ($result.Out + $result.Err) -replace '\x1b\[[0-9;]*m','' -replace '[\s|]+',''
    return [pscustomobject]@{ Code = $result.Code; All = $all; State = $state; Report = $report
                              Launches = $launches; Survived = $result.Survived
                              Probe = $(if ($probes.Count) { $probes[0].FullName } else { $null }) }
}
function Check-Failed($Case, [string]$Name) {
    Check ($Case.Code -ne 0) ($Name + ' returns a failure code')
    Check ($Case.State['result'] -eq 'failed') ($Name + ' is recorded as failed')
    Check ($Case.State['failures'].Split(',') -contains $Name) ($Name + ' expected, got ' + $Case.State['failures'])
}
function Check-Stopped($Case) {
    Check (!$Case.Survived) 'own child is gone'
    Check ($Case.State['child_may_remain'] -eq '0') 'own child confirmed stopped'
}

$limitLine = '$limitMs = 1000 * $(if ($Mode -eq ''verify'') { 10 * $Seconds + 60 } else { $Seconds + 30 })'
$shortLimit = @{ $limitLine = '$limitMs = 4000' }
$copyLine = '$copy = $pipe.CopyToAsync($reportFile)'
# Accepts one part of the output, then fails like a full disk.
$badCopy = @{ $copyLine = '$partBuffer = New-Object ''byte[]'' 4096; $copy = $pipe.CopyToAsync([IO.MemoryStream]::new($partBuffer))' }
$statusLine = 'Save-File $statusFile ($summary + [char]10) ''status_save_failed'''
$metricsLine = 'Save-File $metricsFile (($lines -join [Environment]::NewLine) + [Environment]::NewLine) ''gpu_save_failed'''
$nameCode = '[guid]::NewGuid().ToString(''N'')'

function Test-Engine([string]$Engine) {
    # Normal exit, with the arguments unchanged.
    $case = Invoke-Case $Engine (New-Case 'ok') @('-Mode','exact')
    Check ($case.Code -eq 0) ('normal run: ' + $case.All)
    Check ($case.State['result'] -eq 'passed' -and $case.State['exit_code'] -eq '0') 'normal state'
    Check ($case.Report.EndsWith("599`t0`t1`t0`t0`t1`t2`n")) 'complete report'
    Check-Stopped $case
    Check-Failed (Invoke-Case $Engine (New-Case 'short') @('-Mode','raw')) 'report_incomplete'
    $folder = New-Case 'ok'
    $case = Invoke-Case $Engine $folder @('-Mode','hevc420','-Candidate','1','-Pixels')
    Check ($case.Code -eq 0) ('pixel run: ' + $case.All)
    Check ([IO.File]::ReadAllText((Join-Path $folder 'args.txt')) -ceq '--compression-test hevc420 hdr 10 0 --mft 1 --pixels') 'child arguments'

    Check-Failed (Invoke-Case $Engine (New-Case 'cutpixels') @('-Mode','hevc420','-Candidate','1','-Pixels')) 'report_incomplete'
    Check-Failed (Invoke-Case $Engine (New-Case 'ok') @('-Mode','hevc420','-Candidate','2','-Pixels')) 'report_incomplete'

    # Rejected options never start a child.
    $case = Invoke-Case $Engine (New-Case 'ok') @('-Mode','vpl422','-Color','sdr')
    Check ($case.Code -ne 0 -and $case.Launches -eq 0 -and !$case.Probe) 'invalid options stop early'

    # Both pipes exceed their buffers. stderr is counted up to a fixed limit.
    $case = Invoke-Case $Engine (New-Case 'long') @('-Mode','raw')
    Check ($case.Code -eq 0) ('long output: ' + $case.All)
    Check ($case.Report.Length -gt 130000 -and $case.Report.EndsWith("599`t0`t1`t0`t0`t1`t2`n")) 'complete long report'
    Check ($case.State['stderr_truncated'] -eq '1') 'bounded stderr'

    # Unsuccessful and empty children.
    $case = Invoke-Case $Engine (New-Case 'failed') @('-Mode','raw')
    Check-Failed $case 'nonzero_exit'
    Check ($case.State['exit_code'] -eq '7' -and $case.Report.Contains('encoder_failed')) 'original failure kept'
    Check-Failed (Invoke-Case $Engine (New-Case 'empty') @('-Mode','raw')) 'report_missing'

    # AC-169. A disabled query is an explicit unknown. Nothing counts as a pass.
    foreach ($mode in @('vpl422','vpl420','vpl420-8')) {
        $case = Invoke-Case $Engine (New-Case 'disabled') @('-Mode',$mode)
        Check ($case.Code -ne 0 -and $case.All.Contains('query_disabled') -and $case.Launches -eq 0 -and !$case.Probe) 'disabled before any child'
    }

    # A sender disappearing after preflight fails in the real Process.Start.
    # Avoid opening an invalid image, which can trigger an interactive OS dialog.
    $folder = New-Case 'ok'
    $case = Invoke-Case $Engine $folder @('-Mode','raw') @{
        '$proc.StartInfo.FileName = $exe' = '$proc.StartInfo.FileName = $exe + ".missing"'
    }
    Check-Failed $case 'start_failed'
    Check ($case.State['exit_code'] -eq 'unknown' -and $case.Launches -eq 0) 'no child after a start failure'

    # Deadlines, including modes that had no limit or no cleanup before.
    foreach ($options in @(@('-Mode','verify'),@('-Mode','raw','-SampleGpu'),@('-Mode','hevc420','-Candidate','0'))) {
        $case = Invoke-Case $Engine (New-Case 'hang') $options $shortLimit
        Check-Failed $case 'deadline_exceeded'
        Check-Stopped $case
        Check ($case.State['deadline_exceeded'] -eq '1' -and $case.State['stopped_by_runner'] -eq '1') 'deadline state'
        Check ($case.Report.Contains('partial')) 'partial output kept'
        if ($options -contains '-SampleGpu') { Check (Test-Path -LiteralPath (Join-Path $case.Probe 'gpu.tsv')) 'GPU samples kept' }
    }

    # The output copy fails partway. The child can still end by itself, or not.
    $case = Invoke-Case $Engine (New-Case 'long') @('-Mode','raw') $badCopy
    Check-Failed $case 'report_copy_failed'
    Check-Stopped $case
    Check ($case.State['exit_code'] -eq '0' -and $case.State['stopped_by_runner'] -eq '0') 'exit code kept after a copy failure'
    $case = Invoke-Case $Engine (New-Case 'longhang') @('-Mode','raw') $badCopy
    Check-Failed $case 'report_copy_failed'
    Check-Stopped $case
    Check ($case.State['stopped_by_runner'] -eq '1' -and $case.State['deadline_exceeded'] -eq '0') 'stopped after a copy failure'

    # Late save failures fail the run and leave the finished report alone.
    $case = Invoke-Case $Engine (New-Case 'ok') @('-Mode','raw') @{ $statusLine = '$statusFile.Dispose(); ' + $statusLine }
    Check ($case.Code -ne 0 -and $case.All.Contains('status_save_failed')) 'status save failure'
    Check ($case.Report.Contains('# fr41') -and !$case.State.ContainsKey('result')) 'report kept without a verdict'
    $case = Invoke-Case $Engine (New-Case 'ok') @('-Mode','raw','-SampleGpu') @{ $metricsLine = '$metricsFile.Dispose(); ' + $metricsLine }
    Check-Failed $case 'gpu_save_failed'
    Check ($case.State['exit_code'] -eq '0') 'exit code kept after a GPU save failure'

    # Result path problems are found before a child exists.
    $folder = New-Case 'ok'
    $taken = Join-Path $folder 'probe-taken'
    [void][IO.Directory]::CreateDirectory($taken)
    [IO.File]::WriteAllText((Join-Path $taken 'frames.tsv'),'earlier result')
    $case = Invoke-Case $Engine $folder @('-Mode','raw') @{ $nameCode = '''taken''' }
    Check ($case.Code -ne 0 -and $case.Launches -eq 0) 'existing directory stops the run'
    Check ($case.Report -ceq 'earlier result' -and @(Get-ChildItem -LiteralPath $taken).Count -eq 1) 'earlier result untouched'
    $case = Invoke-Case $Engine (New-Case 'ok') @('-Mode','raw') @{ "'exit.tsv'" = "'missing/exit.tsv'" }
    Check ($case.Code -ne 0 -and $case.Launches -eq 0 -and $case.All.Contains('prepare_failed')) 'unwritable result stops the run'

    # Termination cannot be confirmed. This copy never stops its child.
    $edits = @{ $limitLine = '$limitMs = 4000'; '$proc.Kill()' = '$null = 0'; '$proc.WaitForExit(5000)' = '$proc.WaitForExit(300)' }
    $case = Invoke-Case $Engine (New-Case 'hang') @('-Mode','raw') $edits
    Check-Failed $case 'child_exit_unconfirmed'
    Check ($case.Survived -and $case.State['child_may_remain'] -eq '1') 'remaining child is reported'
    Check ($case.State['exit_code'] -eq 'unknown' -and $case.All.Contains('maystillberunning')) 'no invented exit code'

    # Another process keeps the pipe open after the child has exited.
    $case = Invoke-Case $Engine (New-Case 'holder') @('-Mode','raw')
    Check-Failed $case 'report_pipe_open'
    Check ($case.State['exit_code'] -eq '0' -and $case.Report.Contains('# fr41')) 'available output kept'
}

try {
    if ($IsWindows) {
        $code = Join-Path $root 'child.cs'
        [IO.File]::WriteAllText($code,$windowsChild)
        $compiler = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
        $built = Start-Bounded $compiler @('/nologo','/target:exe',('/out:' + $childFile),$code) 60000 ''
        Check ($built.Code -eq 0) ('child compiler: ' + $built.Out)
        # The runner also supports the PowerShell version included with Windows.
        $engines = @((Join-Path $PSHOME 'pwsh.exe'),(Join-Path $env:WINDIR 'System32\WindowsPowerShell\v1.0\powershell.exe'))
    } else {
        [IO.File]::WriteAllText($childFile,$unixChild.Replace("`r`n","`n") + "`n")
        $engines = @(Join-Path $PSHOME 'pwsh')
    }
    # Same executable name as the child, from another folder. Never a target.
    $info = [Diagnostics.ProcessStartInfo]::new((Join-Path (New-Case 'control') 'FrameRelay.exe'))
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $control = [Diagnostics.Process]::Start($info)
    foreach ($engine in $engines) {
        Test-Engine $engine
        Write-Output ('runner44 passed: ' + [IO.Path]::GetFileName($engine))
    }
} finally {
    if ($null -ne $control) {
        if (!$control.HasExited) { $control.Kill(); [void]$control.WaitForExit(5000) }
        $control.Dispose()
    }
    # The pipe holder ends by itself within 12 seconds and locks its file on Windows.
    for ($i = 0; $i -lt 30 -and (Test-Path -LiteralPath $root); $i++) {
        try { [IO.Directory]::Delete($root,$true) } catch { [Threading.Thread]::Sleep(500) }
    }
    if (Test-Path -LiteralPath $root) { Write-Warning ('Temporary files remain in ' + $root) }
}
