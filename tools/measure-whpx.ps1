# Runs the measurement kernel ("make measure-iso" in WSL) in QEMU for Windows with the WHPX accelerator: WSL2 on
# Windows 10 has no nested virtualization, so QEMU inside it can only emulate (TCG).
# Needs QEMU for Windows and the Windows feature "Windows Hypervisor Platform" (HypervisorPlatform). BIOS boot only:
# the UEFI firmware of QEMU for Windows needs pflash drives, and the measurements do not need UEFI.
# Usage, from Windows PowerShell: tools\measure-whpx.ps1 [-Cpus 7] [-Memory 4G] [-Timeout 3600] [-Expect "..."]
# The ISO is copied to a local folder (QEMU reads \\wsl.localhost slowly); the tables go to build\measure\results.md,
# the whole serial log to build\measure\serial-whpx.log. Exit code 0 only when the expected line was printed.
# Saved as UTF-8 with a BOM: Windows PowerShell 5.1 reads a script without one in the ANSI code page.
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
if(-not (Test-Path $Iso)) { throw "No image $Iso`: run ""make measure-iso"" in WSL first" }
if(-not (Test-Path $Qemu)) { throw "No QEMU at $Qemu`: install QEMU for Windows or pass -Qemu" }
New-Item -ItemType Directory -Force $build | Out-Null
$work = Join-Path $env:TEMP "plurality-whpx"
New-Item -ItemType Directory -Force $work | Out-Null
Copy-Item $Iso (Join-Path $work "plurality.iso") -Force
$log = Join-Path $work "serial.log"
$stderr = Join-Path $work "stderr.txt"
Remove-Item $log, $stderr -ErrorAction SilentlyContinue

$arguments = @("-accel", "whpx", "-M", "q35", "-m", $Memory, "-smp", "$Cpus", "-no-reboot", "-display", "none",
    "-cdrom", "`"$(Join-Path $work 'plurality.iso')`"", "-serial", "file:`"$log`"")
$started = Get-Date
$process = Start-Process -FilePath $Qemu -ArgumentList $arguments -PassThru -WindowStyle Hidden -RedirectStandardError $stderr
$deadline = $started.AddSeconds($Timeout)
$result = "timeout"
while((Get-Date) -lt $deadline)
{
    $exited = $process.HasExited
    if(Test-Path $log)
    {
        if(Select-String -Path $log -SimpleMatch $Expect -Quiet) { $result = "pass"; break }
        # Let the rest of the dump reach the log
        if(Select-String -Path $log -SimpleMatch "PANIC" -Quiet) { Start-Sleep 1; $result = "panic"; break }
    }
    # Checked before the log: the last lines are in it when QEMU has exited
    if($exited) { $result = "exited"; break }
    Start-Sleep -Milliseconds 500
}
if(-not $process.HasExited) { Stop-Process -Id $process.Id -Force; $process.WaitForExit() }

# The kernel prints CR LF and may color the console: plain lines in the files
$lines = @()
if(Test-Path $log)
{
    $lines = Get-Content $log -Encoding UTF8 | ForEach-Object { ($_ -replace "$([char]27)\[[0-9;=]*[A-Za-z]", "") -replace "`r", "" }
}
$utf8 = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllLines((Join-Path $build "serial-whpx.log"), [string[]]$lines, $utf8)

# The host: the kernel sees only the virtual processor
$processor = (Get-CimInstance Win32_Processor | Select-Object -First 1).Name.Trim()
$system = Get-CimInstance Win32_OperatingSystem
$qemuVersion = (& $Qemu --version | Select-Object -First 1)
$tables = New-Object System.Collections.Generic.List[string]
$tables.Add("Хост: $processor; $($system.Caption) ($($system.BuildNumber)); $qemuVersion, ``-accel whpx -smp $Cpus -m $Memory``; " +
    "запуск $($started.ToString('yyyy-MM-dd HH:mm')), $([int]((Get-Date) - $started).TotalSeconds) с.")
$tables.Add("")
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
    Get-Content $stderr -ErrorAction SilentlyContinue
    $lines | Select-Object -Last 30
    exit 1
}
exit 0
