# Repeatedly run one functional test binary in parallel workers and keep the
# output of every crash/hang plus a crash dump, so a rare Windows teardown
# crash leaves its [phase] lines and a stack behind.
#
# The dump (first $DumpWorkers workers) is produced by procdump as the
# launcher, so the runner needs no WER registry change and no extra setup;
# the remaining workers run the binary directly, which is cheaper and keeps
# the plain timing shape of the failing CI leg.
#
# ASCII only: PowerShell 5.1 on the runners reads this without a BOM.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [Parameter(Mandatory = $true)][string]$OutDir,
  [string]$ProcDump = "",
  [int]$Runs = 1500,
  [int]$Workers = 4,
  [int]$DumpWorkers = 1,
  [int]$DumpRuns = 300,
  [int]$TimeoutSec = 45
)

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$workerScript = Join-Path $OutDir "worker.ps1"
$workerBody = @'
param([int]$Id, [int]$Runs, [string]$Exe, [string]$ProcDump, [string]$OutDir, [int]$TimeoutSec)
$dumpDir = Join-Path $OutDir ("dumps-w{0}" -f $Id)
New-Item -ItemType Directory -Force -Path $dumpDir | Out-Null
$seenDumps = 0
for ($i = 1; $i -le $Runs; $i++) {
  $out = Join-Path $OutDir ("w{0}-last.out" -f $Id)
  $err = Join-Path $OutDir ("w{0}-last.err" -f $Id)
  if ($ProcDump -ne "") {
    $p = Start-Process -FilePath $ProcDump -NoNewWindow -PassThru `
          -ArgumentList @("-accepteula", "-e", "-ma", "-x", $dumpDir, $Exe) `
          -RedirectStandardOutput $out -RedirectStandardError $err
  } else {
    $p = Start-Process -FilePath $Exe -NoNewWindow -PassThru `
          -RedirectStandardOutput $out -RedirectStandardError $err
  }
  $finished = $p.WaitForExit($TimeoutSec * 1000)
  if ($finished) {
    # The int overload does not always populate ExitCode on PowerShell 5.1;
    # the parameterless WaitForExit also drains the redirected streams.
    [void]$p.WaitForExit()
    $p.Refresh()
  }
  if (-not $finished) {
    & taskkill /PID $p.Id /T /F 2>&1 | Out-Null
    [void]$p.WaitForExit(10000)
    Add-Content -Path (Join-Path $OutDir "failures.txt") `
      -Value ("worker={0} iteration={1} HANG>{2}s" -f $Id, $i, $TimeoutSec)
    Copy-Item $out (Join-Path $OutDir ("w{0}-hang-{1}.out" -f $Id, $i)) -ErrorAction SilentlyContinue
    Copy-Item $err (Join-Path $OutDir ("w{0}-hang-{1}.err" -f $Id, $i)) -ErrorAction SilentlyContinue
    break
  }
  $exit = $p.ExitCode
  $dumps = @(Get-ChildItem -Path $dumpDir -Filter *.dmp -ErrorAction SilentlyContinue)
  $crashed = ($dumps.Count -gt $seenDumps) -or (($null -ne $exit) -and ($exit -lt 0))
  if ($crashed) {
    $line = "worker={0} iteration={1} exit={2} dumps={3}" -f $Id, $i, $exit, $dumps.Count
    Add-Content -Path (Join-Path $OutDir "failures.txt") -Value $line
    Copy-Item $out (Join-Path $OutDir ("w{0}-fail-{1}.out" -f $Id, $i)) -ErrorAction SilentlyContinue
    Copy-Item $err (Join-Path $OutDir ("w{0}-fail-{1}.err" -f $Id, $i)) -ErrorAction SilentlyContinue
    $seenDumps = $dumps.Count
    break
  }
  if (($null -ne $exit) -and ($exit -ne 0)) {
    # A check failure (exit 1) is not this harness's target, but record it.
    Add-Content -Path (Join-Path $OutDir "failures.txt") `
      -Value ("worker={0} iteration={1} exit={2} (non-crash)" -f $Id, $i, $exit)
  }
  if (($i % 200) -eq 0) {
    Add-Content -Path (Join-Path $OutDir ("w{0}-progress.txt" -f $Id)) -Value $i
  }
}
'@
Set-Content -Path $workerScript -Value $workerBody -Encoding UTF8

Write-Host "exe=$Exe procdump=$ProcDump runs=$Runs workers=$Workers dumpworkers=$DumpWorkers dumpruns=$DumpRuns out=$OutDir"
$procs = @()
for ($w = 1; $w -le $Workers; $w++) {
  $pd = ""
  $runs = $Runs
  if ($ProcDump -ne "" -and $w -le $DumpWorkers) { $pd = $ProcDump; $runs = $DumpRuns }
  $workerArgs = @(
    "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $workerScript,
    "-Id", $w, "-Runs", $runs, "-Exe", $Exe, "-OutDir", $OutDir,
    "-TimeoutSec", $TimeoutSec)
  # Start-Process rejects an ArgumentList entry that is an empty string. Only
  # append -ProcDump for the workers that actually use it.
  if ($pd -ne "") {
    $workerArgs += @("-ProcDump", $pd)
  }
  $procs += Start-Process -FilePath "powershell.exe" -PassThru -NoNewWindow -ArgumentList $workerArgs
}
foreach ($p in $procs) { $p.WaitForExit() }

if (Test-Path (Join-Path $OutDir "failures.txt")) {
  Write-Host "=== crashes / hangs / non-zero exits ==="
  Get-Content (Join-Path $OutDir "failures.txt")
} else {
  Write-Host "=== no crash, hang or non-zero exit ==="
}
