# Repeatedly run one functional test binary in parallel workers and keep the
# output + exit code of any crash or hang, so a rare Windows teardown problem
# leaves its [phase] lines behind.
#
# Each worker uses System.Diagnostics.Process directly (not Start-Process):
# that gives a reliable ExitCode and drains both redirected streams without
# the per-iteration temp-file handle problems Start-Process has here.
#
# ASCII only: PowerShell 5.1 on the runners reads this without a BOM.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [Parameter(Mandatory = $true)][string]$OutDir,
  [int]$Runs = 2000,
  [int]$Workers = 4,
  [int]$TimeoutSec = 45
)

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$workerScript = Join-Path $OutDir "worker.ps1"
$workerBody = @'
param([int]$Id, [int]$Runs, [string]$Exe, [string]$OutDir, [int]$TimeoutSec)
$ErrorActionPreference = "Stop"
$fail = Join-Path $OutDir "failures.txt"
$progress = Join-Path $OutDir ("w{0}-progress.txt" -f $Id)
for ($i = 1; $i -le $Runs; $i++) {
  try {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $Exe
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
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
    if ($exit -ne 0) {
      $kind = "non-zero"
      if ($exit -lt 0) { $kind = "crash" }
      Add-Content $fail ("worker={0} iteration={1} exit={2} ({3})" -f $Id, $i, $exit, $kind)
      [IO.File]::WriteAllText((Join-Path $OutDir ("w{0}-fail-{1}.out" -f $Id, $i)), $outTask.Result)
      [IO.File]::WriteAllText((Join-Path $OutDir ("w{0}-fail-{1}.err" -f $Id, $i)), $errTask.Result)
      if ($exit -lt 0) { break }
    }
  } catch {
    Add-Content (Join-Path $OutDir "worker-errors.txt") `
      ("worker={0} iteration={1} error={2}" -f $Id, $i, $_.Exception.Message)
    break
  }
  if (($i % 200) -eq 0) { Add-Content $progress $i }
}
Add-Content (Join-Path $OutDir ("w{0}-done.txt" -f $Id)) "finished"
'@
Set-Content -Path $workerScript -Value $workerBody -Encoding UTF8

Write-Host "exe=$Exe runs=$Runs workers=$Workers out=$OutDir"
$procs = @()
for ($w = 1; $w -le $Workers; $w++) {
  $procs += Start-Process -FilePath "powershell.exe" -PassThru -NoNewWindow -ArgumentList @(
    "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $workerScript,
    "-Id", $w, "-Runs", $Runs, "-Exe", $Exe, "-OutDir", $OutDir,
    "-TimeoutSec", $TimeoutSec)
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
