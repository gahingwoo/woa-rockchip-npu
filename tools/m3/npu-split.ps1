# npu-split.ps1 - where a decode token goes on Windows (TaishanPi 4M, RK3588 NPU):
# CPU, wait, submit. About 8 minutes, administrator PowerShell (SSH will do).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\mcdm\npu-split.ps1
#
# Ran on the board on 2026-12-24 (docs/dev/performance.md has its numbers).
#
# Needs the charsiu package in C:\mcdm (charsiu_run.exe, rk3588_gemm_bench.exe,
# long.txt) and a model in C:\npu. The Linux protocol (board log r572) wants
# Qwen3-0.6B-Q8_0.gguf with Qwen3-0.6B-Q8_0.gguf.aclip beside it; without them
# the script uses Qwen3-0.6B-Q4_0.gguf and says so on every line.
#
# What it runs, all on the driver that is bound now:
#   1  the protocol's two arms (w4 = int4 with the step table, w8 = int8), 3 timed
#      runs each, interleaved, then one run each with charsiu's profile
#   2  one profiled run of each arm with ONE thing changed (the split)
#   3  rk3588_gemm_bench at the three decode shapes Linux has medians for
#   4  the NPU interrupts on one big core (restarts the NPU device twice;
#      -NoIrq leaves it out), then processor idle off (-NoIdle leaves it out)
# Every run also records, per CPU, interrupts/s, DPCs/s, DPC % and busy %.
#
# It changes two settings and puts both back at the end (also after Ctrl+C
# in most cases; the last lines of the output say what to check):
#   Enum\ACPI\RKCP3588\0\Device Parameters\Interrupt Management\Affinity Policy
#   powercfg IDLEDISABLE of the active scheme
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only

param(
    [string]$Bin = 'C:\mcdm',
    [string]$Q8 = 'C:\npu\Qwen3-0.6B-Q8_0.gguf',
    [string]$Q4 = 'C:\npu\Qwen3-0.6B-Q4_0.gguf',
    [string]$Out = 'C:\mcdm\split',
    [int]$Tokens = 128,
    [int]$Reps = 3,
    [switch]$NoIrq,
    [switch]$NoIdle,
    [switch]$OnlyIrq,    # part 1 and the interrupt part only
    [switch]$Short       # parts 1 and 3 only, about 3 minutes
)

$ErrorActionPreference = 'Continue'
$Inv = [Globalization.CultureInfo]::InvariantCulture
$Dev = 'ACPI\RKCP3588\0'
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Sum = Join-Path $Out 'summary.txt'
$T0 = Get-Date
function Say([string]$t) { Write-Host $t; Add-Content -Path $Sum -Value $t }
function Num([string]$s) { return [double]::Parse($s, $Inv) }
function F([double]$v, [string]$fmt) { return $v.ToString($fmt, $Inv) }
function Last([string]$t, [string]$re) {
    $m = [regex]::Matches($t, $re)
    if (-not $m.Count) { return 0.0 }
    return Num $m[$m.Count - 1].Groups[1].Value
}
function LastText([string]$t, [string]$re) {
    $m = [regex]::Matches($t, $re)
    if (-not $m.Count) { return '' }
    return $m[$m.Count - 1].Value
}

Say "== npu-split $(Get-Date -Format s)"
foreach ($f in 'charsiu_run.exe', 'rk3588_gemm_bench.exe', 'long.txt') {
    if (-not (Test-Path (Join-Path $Bin $f))) { Say "STOP: $Bin\$f is missing"; exit 1 }
}

# ---- which model: the protocol's file if it is there
$Model = $Q8; $His = $true
if (-not (Test-Path $Q8)) { $Model = $Q4; $His = $false }
if (-not (Test-Path $Model)) { Say "STOP: no model ($Q8 or $Q4)"; exit 1 }
$Aclip = "$Model.aclip"
$HasTable = Test-Path $Aclip
Say "model: $Model ($([int]((Get-Item $Model).Length / 1MB)) MB)$(if (-not $His) { ' - NOT the protocol''s file (Q8_0), the same arms on Q4_0' })"
Say "step table: $(if ($HasTable) { $Aclip } else { 'NONE - the int4 arm runs with plain steps: the speed is comparable, the TEXT is not' })"

# ---- the driver, the clock plan, the CPUs
$svc = "$((Get-PnpDeviceProperty -InstanceId $Dev -KeyName 'DEVPKEY_Device_Service' -ErrorAction SilentlyContinue).Data)"
$ver = "$((Get-PnpDeviceProperty -InstanceId $Dev -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction SilentlyContinue).Data)"
$Drv = switch ($svc) { 'rknpu' { 'kmdf' } 'rknpumcdm' { 'mcdm' } default { '' } }
if (-not $Drv) { Say "STOP: no NPU driver on $Dev (service '$svc')"; exit 1 }
Say "driver: $svc $ver ($Drv); Windows $([Environment]::OSVersion.Version)"
Say "power scheme: $((powercfg /getactivescheme) -join ' ')"

$CpuSrc = @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class SplitCpu
{
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool GetSystemCpuSetInformation(byte[] b, int len, out int ret, IntPtr p, int f);
    // "index:class" of every logical processor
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
$Big = @(); $Little = @()
try {
    if (-not ('SplitCpu' -as [type])) { Add-Type -TypeDefinition $CpuSrc }
    $all = @([SplitCpu]::All())
    $top = ($all | ForEach-Object { [int]($_ -split ':')[1] } | Measure-Object -Maximum).Maximum
    $Big = @($all | Where-Object { [int]($_ -split ':')[1] -eq $top } | ForEach-Object { [int]($_ -split ':')[0] })
    $Little = @($all | Where-Object { [int]($_ -split ':')[1] -ne $top } | ForEach-Object { [int]($_ -split ':')[0] })
    Say "CPUs (index:efficiency class): $($all -join ' '); big: $($Big -join ','); little: $($Little -join ',')"
} catch { Say "CPU classes not read: $($_.Exception.Message)" }
if (-not $Big.Count) { $Big = @(4, 5, 6, 7); $Little = @(0, 1, 2, 3); Say 'assuming big cores 4-7' }

# ---- per-CPU counters, raw, so no localized counter names
function Snap {
    try {
        return @(Get-CimInstance -ClassName Win32_PerfRawData_Counters_ProcessorInformation -ErrorAction Stop |
            Where-Object { $_.Name -match '^\d+,\d+$' })
    } catch { return @() }
}
# one line: for each CPU "n: interrupts/s DPCs/s DPC% irq% busy%"
function Cpu-Delta($a, $b) {
    $o = @()
    foreach ($y in ($b | Sort-Object { [int](($_.Name -split ',')[1]) })) {
        $x = $a | Where-Object { $_.Name -eq $y.Name } | Select-Object -First 1
        if (-not $x) { continue }
        $dt = [double]$y.Timestamp_Sys100NS - [double]$x.Timestamp_Sys100NS
        if ($dt -le 0) { continue }
        $irq = ([double]$y.InterruptsPersec - [double]$x.InterruptsPersec) / ($dt / 1e7)
        $dpc = ([double]$y.DPCsQueuedPersec - [double]$x.DPCsQueuedPersec) / ($dt / 1e7)
        $dp = 100.0 * ([double]$y.PercentDPCTime - [double]$x.PercentDPCTime) / $dt
        $ip = 100.0 * ([double]$y.PercentInterruptTime - [double]$x.PercentInterruptTime) / $dt
        $busy = 100.0 * (1.0 - ([double]$y.PercentProcessorTime - [double]$x.PercentProcessorTime) / $dt)
        $o += [pscustomobject]@{ cpu = [int](($y.Name -split ',')[1]); irq = $irq; dpc = $dpc; dpcpc = $dp; irqpc = $ip; busy = $busy }
    }
    return $o
}
function CpuLine($d) {
    if (-not $d -or -not @($d).Count) { return '(no per-CPU counters)' }
    return ((@($d) | ForEach-Object { "cpu$($_.cpu) $(F $_.irq '0')/s dpc $(F $_.dpc '0')/s $(F $_.dpcpc '0.0')%+$(F $_.irqpc '0.0')% busy $(F $_.busy '0')%" }) -join '; ')
}

function Quote-Arg([string]$s) {
    if ($s -ne '' -and $s -notmatch '[\s"]') { return $s }
    return '"' + ($s -replace '(\\*)"', '$1$1\"' -replace '(\\+)$', '$1$1') + '"'
}
function Run([string]$exe, [string[]]$a, [hashtable]$envs, [string]$name) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $Bin $exe
    $psi.Arguments = (@($a) | ForEach-Object { Quote-Arg $_ }) -join ' '
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $Out
    foreach ($k in @($psi.EnvironmentVariables.Keys)) { if ($k -like 'CHARSIU_*') { $psi.EnvironmentVariables.Remove($k) } }
    foreach ($k in $envs.Keys) { $psi.EnvironmentVariables[$k] = $envs[$k] }
    $s0 = Snap
    $p = [System.Diagnostics.Process]::Start($psi)
    $so = $p.StandardOutput.ReadToEndAsync()
    $se = $p.StandardError.ReadToEndAsync()
    if (-not $p.WaitForExit(180000)) { try { $p.Kill() } catch {} }
    $p.WaitForExit()
    $s1 = Snap
    [IO.File]::WriteAllText((Join-Path $Out "o-$name.txt"), $so.Result)
    [IO.File]::WriteAllText((Join-Path $Out "e-$name.txt"), $se.Result)
    return [pscustomobject]@{ Code = $p.ExitCode; Text = $so.Result + $se.Result; Stdout = $so.Result; Cpu = (Cpu-Delta $s0 $s1) }
}

# ---- the protocol's prompt: the first 540 bytes of long.txt, 127 tokens
$Prompt = Join-Path $Out 'prompt540.txt'
$bytes = [IO.File]::ReadAllBytes((Join-Path $Bin 'long.txt'))
[IO.File]::WriteAllBytes($Prompt, [byte[]]($bytes[0..539]))

$Base = @{ CHARSIU_NO_WCACHE = '1'; CHARSIU_NPU = '1'; CHARSIU_NPU_QUANT = '1'; CHARSIU_NPU3588_CORES = '3'; CHARSIU_RKNPU_STATS = '1'; CHARSIU_NPU_TRANSPORT = $Drv }
$W4 = @{ CHARSIU_NPU3588_W4 = '1'; CHARSIU_NPU_W4V = '1'; CHARSIU_NPU_W4_GROUP = '1024'; CHARSIU_NPU_KMAX = '1024' }
if ($HasTable) { $W4['CHARSIU_NPU_W4_ACLIP'] = $Aclip }
$W8 = @{ CHARSIU_NPU_W4V = '0' }
function Env-Of([string]$mode, [hashtable]$more) {
    $e = @{}
    foreach ($k in $Base.Keys) { $e[$k] = $Base[$k] }
    $m = if ($mode -eq 'w4') { $W4 } else { $W8 }
    foreach ($k in $m.Keys) { $e[$k] = $m[$k] }
    foreach ($k in $more.Keys) { $e[$k] = $more[$k] }
    return $e
}

$script:Rows = @()
# One charsiu_run; a line in the summary; the row kept for the table.
function One([string]$mode, [string]$arm, [hashtable]$more, [int]$threads, [int]$n, [bool]$prof, [string]$tag) {
    $e = Env-Of $mode $more
    if ($prof) { $e['CHARSIU_NPU3588_PROF'] = '1' }
    $name = "$mode-$arm-$tag"
    $r = Run 'charsiu_run.exe' @($Model, '-n', "$n", '-t', "$threads", '--spec', '0', '-f', $Prompt) $e $name
    $t = $r.Text
    $body = ("$($r.Stdout)" -replace "`r", '' -split "`n" | Where-Object { $_ -notmatch 'tok/s|^\[' }) -join "`n"
    $sha = [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash([Text.Encoding]::UTF8.GetBytes($body))).Replace('-', '').Substring(0, 12).ToLower()
    $row = [pscustomobject]@{
        mode = $mode; arm = $arm; tag = $tag; prof = $prof; rc = $r.Code
        ptok = Last $t 'prompt (\d+) tok in'
        pms = Last $t 'prompt \d+ tok in (\d+) ms'
        gen = Last $t 'gen \d+ tok in \d+ ms, ([0-9.]+) tok/s'
        refused = Last $t 'rk3588 NPU(?: \(simulated\))?: \d+ calls[^\n]*?(\d+) refused to the CPU'
        off = [int]($t -match 'OFF after a failure')
        mhz = Last $t 'charsiu rknpu clock: NPU at (\d+) MHz'
        percall = (LastText $t 'prep [0-9.]+, input\+streams [0-9.]+, fini [0-9.]+, submit [0-9.]+, wait [0-9.]+, sums\+fini [0-9.]+ \(\d+ calls\)')
        rounds = (LastText $t 'per token over \d+ tokens: [0-9.]+ tensor-calls, [0-9.]+ rounds')
        cpushare = (LastText $t 'CPU share of decode calls[^\r\n]*')
        stages = (LastText $t 'rknpumcdm stages: [1-9]\d* jobs, [^\r\n]*')
        pinned = [int]($t -match 'on the fast ones')
        sha = $sha
        cpu = $r.Cpu
    }
    $script:Rows += $row
    Say ('{0,-3} {1,-10} {2,-5} prompt {3} tok {4} ms | decode {5} tok/s | NPU {6} MHz | refused {7}{8} | pinned {9} | text {10}' -f $mode, $arm, $tag, $row.ptok, $row.pms, (F $row.gen '0.00'), $row.mhz, $row.refused, $(if ($row.off) { ' NPU OFF' } else { '' }), $row.pinned, $sha)
    if ($row.rc -ne 0 -or $row.gen -le 0) { Say "    exit $($row.rc), no speed line: see e-$name.txt" }
    if ($prof) {
        if ($row.percall) { Say "    per call us: $($row.percall)" }
        if ($row.rounds) { Say "    $($row.rounds)" }
        if ($row.cpushare) { Say "    $($row.cpushare -replace '^.*CPU share', 'CPU share')" }
        if ($row.stages) { Say "    $($row.stages)" }
        Say "    $(CpuLine $row.cpu)"
    }
    return $row
}
# Where the NPU's interrupts went in a run: the CPU with the most.
function IrqCpu($row) {
    if (-not $row.cpu -or -not @($row.cpu).Count) { return -1 }
    return (@($row.cpu) | Sort-Object irq -Descending | Select-Object -First 1).cpu
}
function IrqSays($row) {
    $c = IrqCpu $row
    if ($c -lt 0) { return 'not known (no per-CPU counters)' }
    $two = (@($row.cpu) | Sort-Object irq -Descending | Select-Object -First 2 | ForEach-Object { "cpu$($_.cpu) $(F $_.irq '0')/s" }) -join ', '
    return "cpu$c, $(if ($Big -contains $c) { 'a big core' } else { 'a LITTLE core' }) (most interrupts: $two)"
}

# ---- settings that must go back
function As-System([string]$line) {
    $f = Join-Path $Out 'set.ps1'
    Set-Content -Path $f -Value $line -Encoding ascii
    schtasks /create /tn npusplit /sc once /st 23:59 /ru SYSTEM /f /tr "powershell -NoProfile -ExecutionPolicy Bypass -File $f" | Out-Null
    schtasks /run /tn npusplit | Out-Null
    Start-Sleep 5
    schtasks /delete /tn npusplit /f | Out-Null
}
$PolKey = "HKLM:\SYSTEM\CurrentControlSet\Enum\$Dev\Device Parameters\Interrupt Management\Affinity Policy"
$script:PolWas = $null -ne (Get-ItemProperty -Path $PolKey -Name DevicePolicy -ErrorAction SilentlyContinue)  # an empty key is Windows' own;     # somebody else's policy is left alone
$script:PolSet = $false
$script:IdleSet = $false
function Restart-Npu {
    pnputil /restart-device $Dev | Out-Null
    $code = $LASTEXITCODE
    for ($i = 0; $i -lt 20; $i++) {
        if ((Get-PnpDevice -InstanceId $Dev -ErrorAction SilentlyContinue).Status -eq 'OK') { return $code -eq 0 }
        Start-Sleep 1
    }
    return $false
}
function Put-Back {
    if ($script:IdleSet) {
        powercfg /setacvalueindex SCHEME_CURRENT SUB_PROCESSOR IDLEDISABLE 0 | Out-Null
        powercfg /setdcvalueindex SCHEME_CURRENT SUB_PROCESSOR IDLEDISABLE 0 | Out-Null
        powercfg /setactive SCHEME_CURRENT | Out-Null
        $script:IdleSet = $false
        Say 'processor idle: back on (IDLEDISABLE 0)'
    }
    if ($script:PolSet) {
        # the two values, not the key: Windows keeps an empty one of its own there
        $rm = "Remove-ItemProperty -Path '$PolKey' -Name DevicePolicy -ErrorAction SilentlyContinue; Remove-ItemProperty -Path '$PolKey' -Name AssignmentSetOverride -ErrorAction SilentlyContinue"
        As-System $rm
        $script:PolSet = $false
        $ok = Restart-Npu
        Say "interrupt policy: removed ($($null -eq (Get-ItemProperty -Path $PolKey -Name DevicePolicy -ErrorAction SilentlyContinue))), NPU device restarted ($ok), status $((Get-PnpDevice -InstanceId $Dev -ErrorAction SilentlyContinue).Status)"
    }
}

try {
    # ================= 1: the protocol's two arms =================
    Say ''
    Say "-- 1: the Linux protocol (r572): -n $Tokens -t 4 --spec 0, 540 bytes of long.txt; Linux, same board: w4 34.1-34.4 tok/s (interrupts anywhere), 41.0 (on one A76), 46.2-46.5 (IOMMU kept attached); w8 27.5-27.8, 31.2-31.3; prompt 212-228 ms"
    for ($i = 1; $i -le $Reps; $i++) {
        $order = @('w4', 'w8'); if ($i % 2 -eq 0) { [array]::Reverse($order) }
        foreach ($m in $order) { $null = One $m 'base' @{} 4 $Tokens $false "r$i" }
    }
    $pw4 = One 'w4' 'base' @{} 4 $Tokens $true 'prof'
    $pw8 = One 'w8' 'base' @{} 4 $Tokens $true 'prof'
    Say "the NPU's interrupts land on $(IrqSays $pw8)"

    # ================= 3: the same job as Linux, nothing else =================
    if (-not $OnlyIrq) {
    Say ''
    Say '-- 3: rk3588_gemm_bench, 3 cores, M = 1; Linux medians (r479): K1024 N1024 65-67 us, K1024 N6144 271-272 us, K3072 N1024 147 us'
    $ge = @{ CHARSIU_NPU_TRANSPORT = $Drv; CHARSIU_RKNPU_STATS = '1'; CHARSIU_RKNPU_CRUMBS = 'off' }
    foreach ($s in @(@('1024', '1024'), @('1024', '6144'), @('3072', '1024'))) {
        $r = Run 'rk3588_gemm_bench.exe' @('--k', $s[0], '--n', $s[1], '--m', '1', '--layout', 'w', '--stream', '4096', '--cores', '3', '--reps', '200') $ge "gemm-k$($s[0])-n$($s[1])"
        Say "  $(LastText $r.Text 'bench K=[^\r\n]*')"
        $st = LastText $r.Text 'rknpumcdm stages: [1-9]\d* jobs, [^\r\n]*'
        if ($st) { Say "    $st" }
    }
    foreach ($q in '1', '2') {
        $r = Run 'rk3588_gemm_bench.exe' @('--k', '32', '--n', '32', '--m', '1', '--layout', '1x1', '--cores', '3', '--reps', '500', '--queue', $q) $ge "gemm-floor-q$q"
        Say "  floor, queue ${q}: $(LastText $r.Text 'bench K=[^\r\n]*')"
        if ($q -eq '1') { Say "    $(CpuLine $r.Cpu)" }
    }

    }
    if (-not $Short) {
        # ================= 2: one thing changed, profiled =================
        if (-not $OnlyIrq) {
        Say ''
        Say '-- 2: one thing changed (each against the "base prof" line of its mode)'
        $arms = [ordered]@{
            'frac0'    = @{ e = @{ CHARSIU_NPU3588_CPU_FRAC = '0' }; t = 4 }      # no CPU share: submit + the NPU + wait
            'frac1'    = @{ e = @{ CHARSIU_NPU3588_CPU_FRAC = '1' }; t = 4 }      # the CPU part alone
            't3'       = @{ e = @{}; t = 3 }                                      # one big core left for the kernel's side
            'spin0'    = @{ e = @{ CHARSIU_MCDM_SPIN_US = '0'; CHARSIU_NPU_SPIN_US = '0' }; t = 4 }   # sleep at once: the wake-up path
            'spin3000' = @{ e = @{ CHARSIU_MCDM_SPIN_US = '3000' }; t = 4 }       # never sleep
            'fast'     = @{ e = @{ CHARSIU_MCDM_FAST = '1' }; t = 4 }             # queue 4, lazy signal
            'nopin'    = @{ e = @{ CHARSIU_WIN_SYSFS = '0' }; t = 4 }             # Windows places the threads
        }
        foreach ($a in $arms.Keys) {
            if ($Drv -ne 'mcdm' -and $a -in 'spin3000', 'fast') { continue }
            foreach ($m in 'w8', 'w4') { $null = One $m $a $arms[$a].e $arms[$a].t $Tokens $true 'prof' }
        }

        }
        # ================= 4a: the NPU's interrupts on one big core =================
        if (-not $NoIrq -and -not $script:PolWas) {
            Say ''
            $target = $Big[-1]
            $mask = [uint64]1 -shl $target
            $bl = (([BitConverter]::GetBytes($mask)) | ForEach-Object { "$_" }) -join ','
            Say "-- 4a: the NPU's interrupts on cpu$target only (DevicePolicy 4, mask 0x$($mask.ToString('x'))); Linux gained 13 % (w8) and 20 % (w4) from this"
            As-System "New-Item -Path '$PolKey' -Force | Out-Null; New-ItemProperty -Path '$PolKey' -Name DevicePolicy -Value 4 -PropertyType DWord -Force | Out-Null; New-ItemProperty -Path '$PolKey' -Name AssignmentSetOverride -Value ([byte[]]($bl)) -PropertyType Binary -Force | Out-Null"
            $script:PolSet = $null -ne (Get-ItemProperty -Path $PolKey -Name DevicePolicy -ErrorAction SilentlyContinue)
            if (-not $script:PolSet) { Say '  the policy was NOT written; part 4a left out' }
            elseif (-not (Restart-Npu)) { Say '  the NPU device did not restart cleanly with the policy; putting it back' }
            else {
                $a8 = One 'w8' 'irq-big' @{} 4 $Tokens $true 'prof'
                $a4 = One 'w4' 'irq-big' @{} 4 $Tokens $true 'prof'
                $now = IrqCpu $a8
                Say "  with the policy the interrupts land on cpu$now$(if ($now -ne $target) { ' - NOT moved: the policy needs a restart of Windows, so these two lines are a repeat of base' })"
                foreach ($i in 1..2) { $null = One 'w8' 'irq-big' @{} 4 $Tokens $false "r$i"; $null = One 'w4' 'irq-big' @{} 4 $Tokens $false "r$i" }
            }
            Put-Back
        } elseif ($script:PolWas) { Say '-- 4a left out: the device already has an interrupt policy' }

        # ================= 4b: processor idle off =================
        if (-not $NoIdle) {
            Say ''
            Say '-- 4b: processor idle off (IDLEDISABLE 1); Linux gained 2 to 5 % from no deep idle'
            powercfg /setacvalueindex SCHEME_CURRENT SUB_PROCESSOR IDLEDISABLE 1 | Out-Null
            powercfg /setdcvalueindex SCHEME_CURRENT SUB_PROCESSOR IDLEDISABLE 1 | Out-Null
            powercfg /setactive SCHEME_CURRENT | Out-Null
            $script:IdleSet = $true
            foreach ($m in 'w8', 'w4') { $null = One $m 'idle-off' @{} 4 $Tokens $true 'prof' }
            Put-Back
        }
    }
} finally {
    Put-Back
}

# ---- the table: medians of the timed runs, and each profiled arm
Say ''
Say '-- medians of the timed runs (decode tok/s, lowest..highest; prompt ms)'
foreach ($g in ($script:Rows | Where-Object { -not $_.prof -and $_.gen -gt 0 } | Group-Object mode, arm)) {
    $v = @($g.Group | ForEach-Object { $_.gen } | Sort-Object)
    $p = @($g.Group | ForEach-Object { $_.pms } | Sort-Object)
    Say ('  {0,-16} n={1}  {2} ({3}..{4}) tok/s, {5} ms a token; prompt {6} ms' -f $g.Name, $v.Count, (F $v[[int][Math]::Floor(($v.Count - 1) / 2)] '0.00'), (F $v[0] '0.00'), (F $v[-1] '0.00'), (F (1000.0 / $v[[int][Math]::Floor(($v.Count - 1) / 2)]) '0.0'), (F $p[[int][Math]::Floor(($p.Count - 1) / 2)] '0'))
}
Say '-- profiled runs: decode tok/s, then us a tensor-call: submit, wait, sums+fini; CPU share us a round'
foreach ($r in ($script:Rows | Where-Object { $_.prof })) {
    $sub = Last $r.percall 'submit ([0-9.]+)'; $wai = Last $r.percall 'wait ([0-9.]+)'; $sf = Last $r.percall 'sums\+fini ([0-9.]+)'
    $cs = Last $r.cpushare '([0-9.]+) us a call'
    Say ('  {0,-3} {1,-10} {2,6} tok/s  submit {3,6} wait {4,6} sums {5,5}  CPU share {6,6}  irq cpu{7}  refused {8}' -f $r.mode, $r.arm, (F $r.gen '0.00'), (F $sub '0.0'), (F $wai '0.0'), (F $sf '0.0'), (F $cs '0.0'), (IrqCpu $r), $r.refused)
}
$texts = @($script:Rows | Where-Object { $_.gen -gt 0 } | Group-Object mode | ForEach-Object { "$($_.Name): $((@($_.Group | ForEach-Object { $_.sha } | Sort-Object -Unique)) -join ' ')" })
Say "text hashes by mode (one hash a mode expected; the text itself is in o-<mode>-base-r1.txt): $($texts -join '; ')"
Say "check at the end: interrupt policy key present: $($null -ne (Get-ItemProperty -Path $PolKey -Name DevicePolicy -ErrorAction SilentlyContinue)) (expected $($script:PolWas)); NPU device: $((Get-PnpDevice -InstanceId $Dev -ErrorAction SilentlyContinue).Status); $((powercfg /getactivescheme) -join ' ')"
Say "took $([int]((Get-Date) - $T0).TotalSeconds) s; send back $Out"
