# Repeatedly run one functional test binary in parallel workers and keep the
# output + exit code of any crash or hang, plus a crash dump for the workers
# that run under procdump.
#
# Workers use System.Diagnostics.Process directly: it gives a reliable
# ExitCode and drains both redirected streams without the per-iteration
# temp-file handle problems Start-Process has here.
#
# ASCII only: PowerShell 5.1 on the runners reads this without a BOM.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [Parameter(Mandatory = $true)][string]$OutDir,
  [string]$ProcDump = "",
  [int]$Runs = 2000,
  [int]$Workers = 4,
  [int]$DumpWorkers = 0,
  [int]$DumpRuns = 600,
  [int]$TimeoutSec = 45
)

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$workerScript = Join-Path $OutDir "worker.ps1"
$workerBody = @'
param([int]$Id, [int]$Runs, [string]$Exe, [string]$ProcDump, [string]$OutDir, [int]$TimeoutSec)
$ErrorActionPreference = "Stop"
$fail = Join-Path $OutDir "failures.txt"
$progress = Join-Path $OutDir ("w{0}-progress.txt" -f $Id)
$dumpDir = Join-Path $OutDir ("dumps-w{0}" -f $Id)
New-Item -ItemType Directory -Force -Path $dumpDir | Out-Null
$seen = 0
for ($i = 1; $i -le $Runs; $i++) {
  try {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    if ($ProcDump -ne "") {
      $psi.FileName = $ProcDump
      $psi.Arguments = '-accepteula -e -ma -x "{0}" "{1}"' -f $dumpDir, $Exe
    } else {
      $psi.FileName = $Exe
    }
    $p = New-Object System.Diagnostics.Process
    $p.StartInfo = $psi
    [void]$p.Start()
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()
    $finished = $p.WaitForExit($TimeoutSec * 1000)
    if (-not $finished) {
      try { $p.Kill() } catch { }
      [void]$p.WaitForExit(5000)
      Add-Content $fail ("worker={0} iteration={1} HANG>{2}s" -f $Id, $i, $TimeoutSec)
      [IO.File]::WriteAllText((Join-Path $OutDir ("w{0}-hang-{1}.out" -f $Id, $i)), $outTask.Result)
      [IO.File]::WriteAllText((Join-Path $OutDir ("w{0}-hang-{1}.err" -f $Id, $i)), $errTask.Result)
      break
    }
    [void]$p.WaitForExit()
    $exit = $p.ExitCode
    $dumps = @(Get-ChildItem -Path $dumpDir -Filter *.dmp -ErrorAction SilentlyContinue)
    $crashed = ($dumps.Count -gt $seen) -or (($null -ne $exit) -and ($exit -lt 0))
    if ($crashed -or (($null -ne $exit) -and ($exit -ne 0))) {
      $kind = "non-zero"
      if ($crashed) { $kind = "crash" }
      Add-Content $fail ("worker={0} iteration={1} exit={2} dumps={3} ({4})" -f $Id, $i, $exit, $dumps.Count, $kind)
      [IO.File]::WriteAllText((Join-Path $OutDir ("w{0}-fail-{1}.out" -f $Id, $i)), $outTask.Result)
      [IO.File]::WriteAllText((Join-Path $OutDir ("w{0}-fail-{1}.err" -f $Id, $i)), $errTask.Result)
      if ($crashed) { break }
    }
  } catch {
    Add-Content (Join-Path $OutDir "worker-errors.txt") `
      ("worker={0} iteration={1} error={2}" -f $Id, $i, $_.Exception.Message)
    break
  }
  if (($i % 100) -eq 0) { Add-Content $progress $i }
}
Add-Content (Join-Path $OutDir ("w{0}-done.txt" -f $Id)) "finished"
'@
Set-Content -Path $workerScript -Value $workerBody -Encoding UTF8

Write-Host "exe=$Exe procdump=$ProcDump runs=$Runs workers=$Workers dumpworkers=$DumpWorkers dumpruns=$DumpRuns out=$OutDir"
$procs = @()
for ($w = 1; $w -le $Workers; $w++) {
  $pd = ""
  # PowerShell is case-insensitive: `$runs` would alias the `$Runs` parameter,
  # so assigning the dump count here would silently shorten every later worker
  # (observed: 4 x 600 instead of 2 x 600 + 2 x 2000). Use a distinct name.
  $workerRuns = $Runs
  if ($ProcDump -ne "" -and $w -le $DumpWorkers) {
    $pd = $ProcDump
    $workerRuns = $DumpRuns
  }
  $workerArgs = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $workerScript,
    "-Id", $w, "-Runs", $workerRuns, "-Exe", $Exe, "-OutDir", $OutDir,
    "-TimeoutSec", $TimeoutSec)
  if ($pd -ne "") { $workerArgs += @("-ProcDump", $pd) }
  $procs += Start-Process -FilePath "powershell.exe" -PassThru -NoNewWindow -ArgumentList $workerArgs
}
foreach ($p in $procs) { $p.WaitForExit() }

if (Test-Path (Join-Path $OutDir "failures.txt")) {
  Write-Host "=== crashes / hangs / non-zero exits ==="
  Get-Content (Join-Path $OutDir "failures.txt")
} else {
  Write-Host "=== no crash, hang or non-zero exit ==="
}
if (Test-Path (Join-Path $OutDir "worker-errors.txt")) {
  Write-Host "=== worker errors ==="
  Get-Content (Join-Path $OutDir "worker-errors.txt")
}
Get-ChildItem $OutDir -Filter "w*-done.txt" | ForEach-Object { Write-Host "done: $($_.Name)" }
Get-ChildItem $OutDir -Recurse -Filter "*.dmp" | ForEach-Object { Write-Host "dump: $($_.FullName) $($_.Length)" }
