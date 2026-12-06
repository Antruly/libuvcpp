# Repeatedly run one functional test binary in parallel workers and keep the
# output of every non-zero exit plus a crash dump, so a rare Windows teardown
# crash leaves its [phase] lines and a stack behind.
#
# The dump is produced by procdump (launcher), not by WER configuration: the
# runner needs no registry change and no admin-only setup.
#
# ASCII only: PowerShell 5.1 on the runners reads this without a BOM.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [Parameter(Mandatory = $true)][string]$OutDir,
  [string]$ProcDump = "",
  [int]$Runs = 500,
  [int]$Workers = 4
)

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$workerScript = Join-Path $OutDir "worker.ps1"
$workerBody = @'
param([int]$Id, [int]$Runs, [string]$Exe, [string]$ProcDump, [string]$OutDir)
$dumpDir = Join-Path $OutDir ("dumps-w{0}" -f $Id)
New-Item -ItemType Directory -Force -Path $dumpDir | Out-Null
$seenDumps = 0
for ($i = 1; $i -le $Runs; $i++) {
  $out = Join-Path $OutDir ("w{0}-last.out" -f $Id)
  $err = Join-Path $OutDir ("w{0}-last.err" -f $Id)
  if ($ProcDump -ne "") {
    $p = Start-Process -FilePath $ProcDump -NoNewWindow -PassThru -Wait `
          -ArgumentList @("-accepteula", "-e", "-ma", "-x", $dumpDir, $Exe) `
          -RedirectStandardOutput $out -RedirectStandardError $err
  } else {
    $p = Start-Process -FilePath $Exe -NoNewWindow -PassThru -Wait `
          -RedirectStandardOutput $out -RedirectStandardError $err
  }
  $dumps = @(Get-ChildItem -Path $dumpDir -Filter *.dmp -ErrorAction SilentlyContinue)
  $crashed = ($dumps.Count -gt $seenDumps) -or ($p.ExitCode -lt 0)
  if ($crashed) {
    $line = "worker={0} iteration={1} exit={2} dumps={3}" -f $Id, $i, $p.ExitCode, $dumps.Count
    Add-Content -Path (Join-Path $OutDir "failures.txt") -Value $line
    Copy-Item $out (Join-Path $OutDir ("w{0}-fail-{1}.out" -f $Id, $i)) -ErrorAction SilentlyContinue
    Copy-Item $err (Join-Path $OutDir ("w{0}-fail-{1}.err" -f $Id, $i)) -ErrorAction SilentlyContinue
    $seenDumps = $dumps.Count
    break
  }
  if ($p.ExitCode -ne 0) {
    # A check failure (exit 1) is not this harness's target, but record it.
    Add-Content -Path (Join-Path $OutDir "failures.txt") `
      -Value ("worker={0} iteration={1} exit={2} (non-crash)" -f $Id, $i, $p.ExitCode)
  }
  if (($i % 200) -eq 0) {
    Add-Content -Path (Join-Path $OutDir ("w{0}-progress.txt" -f $Id)) -Value $i
  }
}
'@
Set-Content -Path $workerScript -Value $workerBody -Encoding UTF8

Write-Host "exe=$Exe procdump=$ProcDump runs=$Runs workers=$Workers out=$OutDir"
$procs = @()
for ($w = 1; $w -le $Workers; $w++) {
  $procs += Start-Process -FilePath "powershell.exe" -PassThru -NoNewWindow -ArgumentList @(
    "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $workerScript,
    "-Id", $w, "-Runs", $Runs, "-Exe", $Exe, "-ProcDump", $ProcDump, "-OutDir", $OutDir)
}
foreach ($p in $procs) { $p.WaitForExit() }

if (Test-Path (Join-Path $OutDir "failures.txt")) {
  Write-Host "=== non-zero exits / crashes ==="
  Get-Content (Join-Path $OutDir "failures.txt")
} else {
  Write-Host "=== no non-zero exit in $($Runs * $Workers) runs ==="
}
