# Runs the measurement kernel ("make measure-iso" in WSL) in QEMU for Windows with the WHPX accelerator: WSL2 on
# Windows 10 has no nested virtualization, so QEMU inside it can only emulate (TCG).
# Needs QEMU for Windows and the Windows feature "Windows Hypervisor Platform" (HypervisorPlatform).
# Usage, from Windows PowerShell: tools\measure-whpx.ps1 [-Cpus 7] [-Memory 4G] [-Timeout 3600] [-Expect "..."]
# The ISO is copied to a local folder (QEMU reads \\wsl.localhost slowly); the tables go to build\measure\results.md,
# the whole serial log to build\measure\serial-whpx.log
param(
    [int]$Cpus = 7,
    [string]$Memory = "4G",
    [int]$Timeout = 3600,
    [string]$Expect = "Plurality: measure complete",
    [string]$Iso = "",
    [string]$Qemu = "C:\Program Files\qemu\qemu-system-x86_64.exe"
)
$ErrorActionPreference = "Stop"
$repository = Split-Path -Parent $PSScriptRoot
$build = Join-Path $repository "build\measure"
if($Iso -eq "") { $Iso = Join-Path $build "plurality.iso" }
$work = Join-Path $env:TEMP "plurality-whpx"
New-Item -ItemType Directory -Force $work | Out-Null
Copy-Item $Iso (Join-Path $work "plurality.iso") -Force
$log = Join-Path $work "serial.log"
Remove-Item $log -ErrorAction SilentlyContinue

$arguments = @("-accel", "whpx", "-M", "q35", "-m", $Memory, "-smp", "$Cpus", "-no-reboot", "-display", "none",
    "-cdrom", "`"$(Join-Path $work 'plurality.iso')`"", "-serial", "file:`"$log`"")
$process = Start-Process -FilePath $Qemu -ArgumentList $arguments -PassThru -WindowStyle Hidden `
    -RedirectStandardError (Join-Path $work "stderr.txt")
$deadline = (Get-Date).AddSeconds($Timeout)
$result = "timeout"
while((Get-Date) -lt $deadline)
{
    if(Test-Path $log)
    {
        if(Select-String -Path $log -SimpleMatch $Expect -Quiet) { $result = "pass"; break }
        if(Select-String -Path $log -SimpleMatch "PANIC" -Quiet) { Start-Sleep 1; $result = "panic"; break }
    }
    if($process.HasExited) { $result = "exited"; break }
    Start-Sleep -Milliseconds 500
}
if(-not $process.HasExited) { Stop-Process -Id $process.Id -Force }

$lines = Get-Content $log -Encoding UTF8
$utf8 = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllLines((Join-Path $build "serial-whpx.log"), $lines, $utf8)
$tables = New-Object System.Collections.Generic.List[string]
$inside = $false
foreach($line in $lines)
{
    if($line -like "=== measure begin*") { $inside = $true; continue }
    if($line -like "=== measure end*") { break }
    if($inside) { $tables.Add($line) }
}
[System.IO.File]::WriteAllLines((Join-Path $build "results.md"), $tables, $utf8)
"measure-whpx: $result ($Cpus CPUs); tables: $(Join-Path $build 'results.md')"
if($result -ne "pass")
{
    Get-Content (Join-Path $work "stderr.txt") -ErrorAction SilentlyContinue
    $lines | Select-Object -Last 30
    exit 1
}
