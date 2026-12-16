# npu-driver.ps1 - which NPU driver is bound to the TaishanPi 4M NPU, and
# switch between rknpu.sys (KMDF) and rknpumcdm.sys (MCDM) without a reboot
# where Windows allows it
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File npu-driver.ps1 -Use show
#   powershell -NoProfile -ExecutionPolicy Bypass -File npu-driver.ps1 -Use mcdm
#   powershell -NoProfile -ExecutionPolicy Bypass -File npu-driver.ps1 -Use kmdf
#
# One device (ACPI\RKCP3588\0), one driver at a time. rknpumcdm.inf ranks
# higher than rknpu.inf, so:
#
#   -Use mcdm   pnputil /add-driver <McdmInf> /install moves the device to it
#   -Use kmdf   pnputil /delete-driver <rknpumcdm's oemNN.inf> /uninstall
#               /force takes the MCDM package out of the store, and the
#               device falls back to rknpu.inf (added again from <KmdfInf>
#               if it is gone)
#
# then pnputil /restart-device if the device did not move by itself. If
# Windows wants a restart (pnputil exit 3010, or the device still on the old
# driver), the script says so and exits 2: restart, then run -Use show.
# Close Task Manager and every charsiu first: an open adapter can veto the
# stop. Run as administrator, from Windows PowerShell 5.1 or PowerShell 7.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only

param(
    [ValidateSet('show', 'kmdf', 'mcdm')][string]$Use = 'show',
    [string]$KmdfInf = 'C:\rknpu\rknpu\rknpu.inf',
    [string]$McdmInf = 'C:\mcdm\rknpumcdm\rknpumcdm.inf'
)

$ErrorActionPreference = 'Continue'
$Dev = 'ACPI\RKCP3588\0'

# The service bound to the device: rknpu, rknpumcdm, or '' (none); and its status.
function Get-Bound {
    $svc = ''
    $st = 'absent'
    $p = Get-PnpDevice -InstanceId $Dev -ErrorAction SilentlyContinue
    if ($p) {
        $st = "$($p.Status)"
        $d = Get-PnpDeviceProperty -InstanceId $Dev -KeyName 'DEVPKEY_Device_Service' -ErrorAction SilentlyContinue
        if ($d -and $d.Data) { $svc = "$($d.Data)" }
    }
    return [pscustomobject]@{ Service = $svc; Status = $st }
}

# The driver store's copies, from the INFs themselves (no pnputil text,
# which is localised): oemNN.inf names whose service binary is ours.
function Get-Staged([string]$sys) {
    Get-ChildItem (Join-Path $env:SystemRoot 'INF\oem*.inf') -ErrorAction SilentlyContinue | Where-Object {
        Select-String -Path $_.FullName -Pattern ("ServiceBinary\s*=.*\\" + [regex]::Escape($sys) + '\s*$') -Quiet
    } | ForEach-Object { $_.Name }
}

function Show {
    $b = Get-Bound
    $kind = switch ($b.Service) { 'rknpumcdm' { 'MCDM (rknpumcdm.sys)' } 'rknpu' { 'KMDF (rknpu.sys)' } default { 'none' } }
    Write-Host "NPU $Dev : $kind, status $($b.Status)"
    Write-Host ("  staged rknpu.sys:     " + ((@(Get-Staged 'rknpu.sys')) -join ' '))
    Write-Host ("  staged rknpumcdm.sys: " + ((@(Get-Staged 'rknpumcdm.sys')) -join ' '))
    return $b
}

function Pnp([string[]]$a) {
    Write-Host "> pnputil $($a -join ' ')"
    & pnputil.exe @a | ForEach-Object { Write-Host "  $_" }
    return $LASTEXITCODE
}

# Wait up to 20 s for the device to sit on `want` and start.
function Wait-For([string]$want) {
    for ($i = 0; $i -lt 20; $i++) {
        $b = Get-Bound
        if ($b.Service -eq $want -and $b.Status -eq 'OK') { return $true }
        Start-Sleep -Seconds 1
    }
    return $false
}

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
$b = Show
if ($Use -eq 'show') { exit 0 }
if (-not $isAdmin) { Write-Host 'FAIL: run as administrator'; exit 1 }
$want = if ($Use -eq 'mcdm') { 'rknpumcdm' } else { 'rknpu' }
if ($b.Service -eq $want -and $b.Status -eq 'OK') { Write-Host "already on $want"; exit 0 }
foreach ($p in 'taskmgr', 'charsiu_run', 'charsiu_ppl', 'charsiu_serve', 'npumcdmtest') {
    if (Get-Process -Name $p -ErrorAction SilentlyContinue) { Write-Host "FAIL: close $p first (it can hold the NPU open)"; exit 1 }
}

$reboot = $false
if ($Use -eq 'mcdm') {
    if (-not (Test-Path $McdmInf)) { Write-Host "FAIL: no $McdmInf (unpack rknpumcdm-arm64 there, or -McdmInf)"; exit 1 }
    $rc = Pnp @('/add-driver', $McdmInf, '/install')
    if ($rc -eq 3010) { $reboot = $true }
} else {
    foreach ($o in @(Get-Staged 'rknpumcdm.sys')) {
        $rc = Pnp @('/delete-driver', $o, '/uninstall', '/force')
        if ($rc -eq 3010) { $reboot = $true }
    }
    if (-not (Wait-For 'rknpu') -and -not @(Get-Staged 'rknpu.sys').Count) {
        if (-not (Test-Path $KmdfInf)) { Write-Host "FAIL: rknpu.sys is not staged and there is no $KmdfInf (-KmdfInf)"; exit 1 }
        $rc = Pnp @('/add-driver', $KmdfInf, '/install')
        if ($rc -eq 3010) { $reboot = $true }
    }
}
if (-not $reboot -and -not (Wait-For $want)) {
    $rc = Pnp @('/restart-device', $Dev)
    if ($rc -eq 3010) { $reboot = $true }
    if (-not $reboot -and -not (Wait-For $want)) { $reboot = $true }
}
$b = Show
if ($b.Service -eq $want -and $b.Status -eq 'OK') { Write-Host "PASS: the NPU is on $want, no restart needed"; exit 0 }
Write-Host "RESTART NEEDED: Windows did not move the device to $want now. Run 'shutdown /r /t 0', then this script with -Use show."
exit 2
