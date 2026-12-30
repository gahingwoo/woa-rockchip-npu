# npu-irq.ps1 - on which processor the NPU's interrupts land, and a way to
# choose it (rknpu.sys and rknpumcdm.sys, RK3576 and RK3588)
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File npu-irq.ps1 -Cpu show
#   powershell -NoProfile -ExecutionPolicy Bypass -File npu-irq.ps1 -Cpu big
#   powershell -NoProfile -ExecutionPolicy Bypass -File npu-irq.ps1 -Cpu 6
#   powershell -NoProfile -ExecutionPolicy Bypass -File npu-irq.ps1 -Cpu off
#
#   show   the policy in the registry, and where the interrupts land now
#   big    the highest-numbered processor of the fastest class
#   <n>    processor n (0 to 63)
#   off    what this script wrote goes away again
#
# Why a script and not driver code: PnP applies an interrupt's affinity from
# the device's registry key when the device starts. rknpumcdm.sys is a
# miniport under dxgkrnl and does not connect its own interrupt, and for
# rknpu.sys (KMDF) the same registry value works with no code at all.
#   https://learn.microsoft.com/windows-hardware/drivers/kernel/interrupt-affinity-and-priority
#   https://learn.microsoft.com/windows-hardware/drivers/ddi/wdm/ne-wdm-_irq_device_policy
#
# What it writes, under the device's "Device Parameters" (SYSTEM's, so through
# a scheduled task that runs as SYSTEM):
#   Interrupt Management\Affinity Policy\DevicePolicy          4 (IrqPolicySpecifiedProcessors)
#   Interrupt Management\Affinity Policy\AssignmentSetOverride the mask, 8 bytes
#   NpuIrqByScript                                             bit 0: the policy is this script's,
#                                                              bit 1: so is the "Interrupt Management" key
# then pnputil /restart-device, a wait for the device to say OK, and the
# proof: interrupts per processor while the NPU works (npumcdmtest burn,
# rk3588_gemm_bench or rknputest m6, found beside this file, in C:\mcdm or in
# C:\rknpu; -Load '<exe> <arguments>' names another). Without such a program
# it says that it could not show where they land.
#
# A policy somebody else wrote is left alone (-Force takes it over). If the
# device does not come back with the policy, the policy is removed and the
# device restarted again. Close charsiu and Task Manager first: an open
# adapter can veto the restart. Not run on a board yet; Linux gained 13 to
# 20 % decode on the RK3588 from the three interrupts on one A76 and lost
# about 1 % on the RK3576, so nothing sets this by default.
#
# Run as administrator, Windows PowerShell 5.1 or PowerShell 7.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only

param(
    [Parameter(Mandatory = $true)][string]$Cpu,
    [string]$Load = '',
    [int]$Seconds = 5,
    [switch]$Force
)

$ErrorActionPreference = 'Continue'
$Inv = [Globalization.CultureInfo]::InvariantCulture
$Here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }

if ($Cpu -notmatch '^(show|big|off|\d{1,2})$') { Write-Host "STOP: -Cpu is show, big, off or a processor number"; exit 1 }

# ---- the device
$Dev = ''
foreach ($d in 'ACPI\RKCP3588\0', 'ACPI\RKCP3576\0') {
    if (Get-PnpDevice -InstanceId $d -ErrorAction SilentlyContinue) { $Dev = $d; break }
}
if (-not $Dev) { Write-Host 'STOP: no NPU device (ACPI\RKCP3588\0 or ACPI\RKCP3576\0)'; exit 1 }
$Par = "HKLM:\SYSTEM\CurrentControlSet\Enum\$Dev\Device Parameters"
$Mgmt = "$Par\Interrupt Management"
$Pol = "$Mgmt\Affinity Policy"

function Dev-Status { return "$((Get-PnpDevice -InstanceId $Dev -ErrorAction SilentlyContinue).Status)" }
function Dev-Service {
    $p = Get-PnpDeviceProperty -InstanceId $Dev -KeyName 'DEVPKEY_Device_Service' -ErrorAction SilentlyContinue
    if ($p -and $p.Data) { return "$($p.Data)" }
    return ''
}
function Marker {
    $v = (Get-ItemProperty -Path $Par -Name NpuIrqByScript -ErrorAction SilentlyContinue).NpuIrqByScript
    if ($null -eq $v) { return 0 }
    return [int]$v
}
# The processors the policy names, as "6" or "4,5" ('' : none, or not a list
# of processors). Bytes and small numbers only: no 64-bit arithmetic.
function Policy-Cpus {
    $p = Get-ItemProperty -Path $Pol -ErrorAction SilentlyContinue
    if (-not $p -or $null -eq $p.DevicePolicy) { return '' }
    if ([int]$p.DevicePolicy -ne 4 -or $null -eq $p.AssignmentSetOverride) { return '' }
    $src = [byte[]]$p.AssignmentSetOverride
    $l = @()
    for ($i = 0; $i -lt 64 -and [int][Math]::Floor($i / 8) -lt $src.Length; $i++) {
        if (([int]$src[[int][Math]::Floor($i / 8)] -shr ($i % 8)) -band 1) { $l += $i }
    }
    return ($l -join ',')
}
function Policy-Text {
    $p = Get-ItemProperty -Path $Pol -ErrorAction SilentlyContinue
    if (-not $p -or $null -eq $p.DevicePolicy) { return 'none (Windows chooses)' }
    $c = Policy-Cpus
    $who = if ((Marker) -band 1) { "this script's" } else { 'not written by this script' }
    if ($c -eq '') { return "DevicePolicy $($p.DevicePolicy), $who" }
    return "processor(s) $c (DevicePolicy 4), $who"
}

# ---- the processors: "index:class" of every one
$CpuSrc = @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class NpuIrqCpu
{
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool GetSystemCpuSetInformation(byte[] b, int len, out int ret, IntPtr p, int f);
    public static string[] All()
    {
        int need;
        List<string> l = new List<string>();
        GetSystemCpuSetInformation(null, 0, out need, GetCurrentProcess(), 0);
        byte[] b = new byte[need];
        if (!GetSystemCpuSetInformation(b, need, out need, GetCurrentProcess(), 0)) return l.ToArray();
        for (int o = 0; o < need; o += BitConverter.ToInt32(b, o)) l.Add(b[o + 14] + ":" + b[o + 18]);
        return l.ToArray();
    }
}
'@
$Big = @()
$Count = [Environment]::ProcessorCount
try {
    if (-not ('NpuIrqCpu' -as [type])) { Add-Type -TypeDefinition $CpuSrc }
    $all = @([NpuIrqCpu]::All())
    if ($all.Count) {
        $top = ($all | ForEach-Object { [int]($_ -split ':')[1] } | Measure-Object -Maximum).Maximum
        $Big = @($all | Where-Object { [int]($_ -split ':')[1] -eq $top } | ForEach-Object { [int]($_ -split ':')[0] } | Sort-Object)
        Write-Host "processors (index:class): $($all -join ' '); fastest class: $($Big -join ',')"
    }
} catch { Write-Host "the processor classes could not be read: $($_.Exception.Message)" }

# ---- as SYSTEM: the lines of $text in a file, run by a task, waited for
function Run-AsSystem([string]$text) {
    $dir = Join-Path $env:SystemRoot 'Temp'
    $f = Join-Path $dir 'npu-irq-set.ps1'
    $done = Join-Path $dir 'npu-irq-set.done'
    Remove-Item -Path $done -Force -ErrorAction SilentlyContinue
    Set-Content -Path $f -Value ($text + "`r`nSet-Content -Path '$done' -Value ok -Encoding ascii") -Encoding ascii
    schtasks /create /tn npuirq /sc once /st 23:59 /ru SYSTEM /rl HIGHEST /f /tr "powershell -NoProfile -ExecutionPolicy Bypass -File $f" | Out-Null
    schtasks /run /tn npuirq | Out-Null
    for ($i = 0; $i -lt 60 -and -not (Test-Path $done); $i++) { Start-Sleep -Milliseconds 500 }
    $ok = Test-Path $done
    schtasks /delete /tn npuirq /f | Out-Null
    Remove-Item -Path $f, $done -Force -ErrorAction SilentlyContinue
    return $ok
}
# 'ok': restarted and running; 'later': running, but Windows did not restart
# it (pnputil's exit code, 3010 = at the next restart of Windows); 'down'.
function Restart-Dev {
    pnputil /restart-device $Dev | Out-Null
    $code = $LASTEXITCODE
    for ($i = 0; $i -lt 30; $i++) {
        if ((Dev-Status) -eq 'OK') { if ($code -eq 0) { return 'ok' } else { return "later (pnputil $code)" } }
        Start-Sleep 1
    }
    return 'down'
}
# The lines that take away what this script wrote (by the marker's bits).
function Remove-Lines([int]$mark) {
    $l = @()
    # the two values, not the key: Windows keeps an empty one of its own there
    if ($mark -band 1) {
        $l += "Remove-ItemProperty -Path '$Pol' -Name DevicePolicy -ErrorAction SilentlyContinue"
        $l += "Remove-ItemProperty -Path '$Pol' -Name AssignmentSetOverride -ErrorAction SilentlyContinue"
    }
    if ($mark -band 2) {
        $l += "if (-not (Get-ChildItem -Path '$Mgmt' -ErrorAction SilentlyContinue) -and -not ((Get-Item -Path '$Mgmt' -ErrorAction SilentlyContinue).Property)) { Remove-Item -Path '$Mgmt' -Force -ErrorAction SilentlyContinue }"
    }
    $l += "Remove-ItemProperty -Path '$Par' -Name NpuIrqByScript -ErrorAction SilentlyContinue"
    return ($l -join "`r`n")
}

# ---- where the interrupts land: per processor, per second, with the NPU at work less without
function Take-Counts {
    try {
        return @(Get-CimInstance -ClassName Win32_PerfRawData_Counters_ProcessorInformation -ErrorAction Stop |
            Where-Object { $_.Name -match '^\d+,\d+$' })
    } catch { return @() }
}
function Rate-Of($a, $b) {
    $r = @{}
    foreach ($y in $b) {
        $x = $a | Where-Object { $_.Name -eq $y.Name } | Select-Object -First 1
        if (-not $x) { continue }
        $dt = ([double]$y.Timestamp_Sys100NS - [double]$x.Timestamp_Sys100NS) / 1e7
        if ($dt -le 0) { continue }
        $r[[int](($y.Name -split ',')[1])] = ([double]$y.InterruptsPersec - [double]$x.InterruptsPersec) / $dt
    }
    return $r
}
function Find-Load {
    if ($Load) { return $Load }
    $svc = Dev-Service
    $dirs = @($Here, 'C:\mcdm', 'C:\rknpu')
    # program, then its arguments, in turn (a flat list: nothing to unroll)
    $want = @()
    if ($svc -eq 'rknpumcdm') { $want += 'npumcdmtest.exe', "burn $Seconds" }
    elseif ($Dev -like '*3588*') { $want += 'rk3588_gemm_bench.exe', '--k 1024 --n 1024 --m 64 --cores 3 --reps 3000' }
    if ($svc -ne 'rknpumcdm') { $want += 'rknputest.exe', 'm6' }
    for ($i = 0; $i + 1 -lt $want.Count; $i += 2) {
        foreach ($d in $dirs) {
            $p = Join-Path $d $want[$i]
            if (Test-Path $p) { return "`"$p`" $($want[$i + 1])" }
        }
    }
    return ''
}
# -1: could not be shown. Prints the table.
function Landing {
    $cmd = Find-Load
    if (-not $cmd) {
        Write-Host 'where they land: NOT SHOWN, no program to make the NPU work (npumcdmtest.exe, rk3588_gemm_bench.exe or rknputest.exe; or -Load)'
        return -1
    }
    $a = Take-Counts
    Start-Sleep -Seconds 2
    $b = Take-Counts
    $idle = Rate-Of $a $b
    if (-not $idle.Count) { Write-Host 'where they land: NOT SHOWN, Windows gives no interrupt counts per processor'; return -1 }
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = 'cmd.exe'
    $psi.Arguments = "/c `"$cmd`""
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.EnvironmentVariables['CHARSIU_NPU_TRANSPORT'] = $(if ((Dev-Service) -eq 'rknpumcdm') { 'mcdm' } else { 'kmdf' })
    $psi.EnvironmentVariables['CHARSIU_RKNPU_CRUMBS'] = 'off'
    $a = Take-Counts
    $p = [System.Diagnostics.Process]::Start($psi)
    $so = $p.StandardOutput.ReadToEndAsync()
    $se = $p.StandardError.ReadToEndAsync()
    if (-not $p.WaitForExit(($Seconds + 60) * 1000)) { try { $p.Kill() } catch {} }
    $p.WaitForExit()
    $b = Take-Counts
    $null = $so.Result; $null = $se.Result
    $busy = Rate-Of $a $b
    $best = -1; $most = 0.0; $sum = 0.0
    $line = @()
    foreach ($c in ($busy.Keys | Sort-Object)) {
        $d = $busy[$c] - $(if ($idle.ContainsKey($c)) { $idle[$c] } else { 0.0 })
        if ($d -gt 0) { $sum += $d }
        if ($d -gt $most) { $most = $d; $best = $c }
        $line += "cpu$c $($d.ToString('0', $Inv))"
    }
    Write-Host "interrupts a second more than idle, while '$cmd' ran (exit $($p.ExitCode)): $($line -join ', ')"
    if ($best -lt 0 -or $most -lt 200 -or $most -lt 0.6 * $sum) {
        Write-Host 'where they land: NOT SHOWN, no processor stands out (did the program run jobs?)'
        return -1
    }
    Write-Host "where they land: cpu$best$(if ($Big.Count) { if ($Big -contains $best) { ', one of the fastest class' } else { ', NOT one of the fastest class' } })"
    return $best
}

Write-Host "$Dev, driver $(Dev-Service), status $(Dev-Status)"
Write-Host "policy: $(Policy-Text)"

if ($Cpu -eq 'show') {
    $null = Landing
    exit 0
}

if ($Cpu -eq 'off') {
    $mark = Marker
    if (-not ($mark -band 1)) { Write-Host 'nothing of this script is there; nothing changed'; exit 0 }
    if (-not (Run-AsSystem (Remove-Lines $mark))) { Write-Host 'STOP: the SYSTEM task did not run (administrator?)'; exit 1 }
    $how = Restart-Dev
    Write-Host "policy now: $(Policy-Text); device restart: $how, status $(Dev-Status)"
    if ($how -ne 'ok') { Write-Host 'the device was not restarted: restart Windows for the change to apply'; exit 2 }
    $null = Landing
    exit 0
}

# ---- big or a number
$target = -1
if ($Cpu -eq 'big') {
    if (-not $Big.Count) { Write-Host 'STOP: the fastest class is not known here; give a processor number'; exit 1 }
    $target = $Big[-1]
} else {
    $target = [int]$Cpu
}
if ($target -lt 0 -or $target -ge $Count -or $target -gt 63) { Write-Host "STOP: no processor $target (0 to $($Count - 1))"; exit 1 }
# Windows makes the key itself, empty: only a DevicePolicy in it is a policy
$had = $null -ne (Get-ItemProperty -Path $Pol -Name DevicePolicy -ErrorAction SilentlyContinue)
$mark = Marker
if ($had -and -not ($mark -band 1) -and -not $Force) {
    Write-Host 'STOP: the device has an interrupt policy this script did not write; -Force takes it over (and -Cpu off then removes it)'
    exit 1
}
# the mask, 8 bytes, low byte first: bit $target
$bytes = (0..7 | ForEach-Object { if ($_ -eq [int][Math]::Floor($target / 8)) { 1 -shl ($target % 8) } else { 0 } }) -join ','
$newMark = 1
if (($mark -band 2) -or -not (Test-Path $Mgmt)) { $newMark = 3 }
$set = @(
    "New-Item -Path '$Pol' -Force | Out-Null",
    "New-ItemProperty -Path '$Pol' -Name DevicePolicy -Value 4 -PropertyType DWord -Force | Out-Null",
    "New-ItemProperty -Path '$Pol' -Name AssignmentSetOverride -Value ([byte[]]($bytes)) -PropertyType Binary -Force | Out-Null",
    "New-ItemProperty -Path '$Par' -Name NpuIrqByScript -Value $newMark -PropertyType DWord -Force | Out-Null"
) -join "`r`n"
if (-not (Run-AsSystem $set)) { Write-Host 'STOP: the SYSTEM task did not run (administrator?)'; exit 1 }
if ((Policy-Cpus) -ne "$target") { Write-Host "STOP: the policy was not written (now: $(Policy-Text))"; exit 1 }
Write-Host "policy written: $(Policy-Text)"
$how = Restart-Dev
if ($how -eq 'down') {
    Write-Host "the device did not come back with the policy (status $(Dev-Status)): taking the policy away again"
    $null = Run-AsSystem (Remove-Lines (Marker))
    $how = Restart-Dev
    Write-Host "policy now: $(Policy-Text); device restart: $how, status $(Dev-Status)"
    if ($how -eq 'down') { Write-Host 'restart Windows: the device is not running' }
    exit 2
}
if ($how -ne 'ok') {
    Write-Host "RESULT: policy set for cpu$target, but Windows did not restart the device ($how): it applies after a restart of Windows; -Cpu off takes it away"
    exit 3
}
Write-Host "device restarted, status $(Dev-Status)"
$at = Landing
if ($at -eq $target) { Write-Host "RESULT: the NPU's interrupts are on cpu$target"; exit 0 }
if ($at -lt 0) { Write-Host "RESULT: policy set for cpu$target, where they land was not shown"; exit 3 }
Write-Host "RESULT: policy set for cpu$target, but they land on cpu${at}: Windows applies it at the next restart of Windows, or not on this interrupt controller"
exit 3
