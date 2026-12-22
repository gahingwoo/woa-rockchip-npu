# npu-bench.ps1 - one short, comparable speed table for the RK3588 NPU
# drivers: rknpu.sys (KMDF) and rknpumcdm.sys (MCDM)
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File npu-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Both
#
# Without -Both it measures the driver that is bound now. With -Both it
# switches to KMDF, measures, switches to MCDM (the default driver, so the
# board is left as it was) and measures again; npu-driver.ps1 does the
# switching and must be beside this file. Run as administrator, with Task
# Manager and every charsiu closed.
#
# Each arm: the logits hash must be 9363d6e93c06e3ac on the NPU with no call
# refused, then -Reps runs of the same prompt and -Tokens tokens. The arms
# of one driver are interleaved and their order is reversed every other
# round. Then one run with charsiu's own profile (not timed).
#
#   now        charsiu as it ships in this build
#   before     SDOT off, no CPU pinning, write-combined heaps: what every
#              build up to woa-rockchip-npu f5ba712 did (the control)
#   no-sdot    pinned, SDOT off
#   no-pin     SDOT, not pinned
#   uncached   MCDM only: CHARSIU_MCDM_CACHED=0, write-combined heaps
#
# The table: "NPU MHz" is the NPU clock while it worked, as the driver
# measured it (a * marks a run in which it dropped for heat; - is a build
# that does not say), then median tok/s for prompt and decode with the lowest
# and highest rep, decode ms a token, the CPU's share of a decode call in us,
# and (MCDM) the driver's part of a D3DKMTRender in us. "CPU MHz" is the slowest big
# core, measured before and after every run. A run where it moved by more than
# 10 % or is below 75 % of full clock is marked and left out of the medians
# ("!2": two left out; "!all": no run was clean, so all are used). "vs" lines call a difference
# only when the two ranges do not overlap, and never compare clean runs with
# marked ones. Results go to Out\results.csv, so a KMDF run and an MCDM run
# with the same -Out compare too.
#
# When the big cores are stuck below 75 % of full clock (at the start, or
# after three such runs in a row) the script says so, prints what it has and
# exits 3: restart Windows and run it again. -KeepGoing measures anyway.
#
# Windows PowerShell 5.1 and PowerShell 7.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only

param(
    [Parameter(Mandatory = $true)][string]$Model,
    [string]$Corpus = '',
    [int]$Reps = 5,
    [int]$Tokens = 64,
    [string]$Bin = '',
    [string]$Out = '.\npu-bench',
    [string[]]$Arms = @(),
    [switch]$Both,
    [switch]$KeepGoing,
    [string]$KmdfInf = 'C:\rknpu\rknpu\rknpu.inf',
    [string]$McdmInf = 'C:\mcdm\rknpumcdm\rknpumcdm.inf',
    # a test of this script without a board: do not ask Windows which driver is bound
    [ValidateSet('', 'kmdf', 'mcdm')][string]$AssumeDriver = ''
)

$ErrorActionPreference = 'Continue'
$Inv = [Globalization.CultureInfo]::InvariantCulture
$Here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
if (-not $Bin) { $Bin = $Here }
if (-not $Corpus) { $Corpus = Join-Path $Here 'long.txt' }
$Bin = (Resolve-Path $Bin).Path
$Want = '9363d6e93c06e3ac'
$Dev = 'ACPI\RKCP3588\0'
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$Stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$Log = Join-Path $Out "log-$Stamp"
New-Item -ItemType Directory -Force -Path $Log | Out-Null
$Csv = Join-Path $Out 'results.csv'

function Say([string]$t) { $t | Tee-Object -FilePath (Join-Path $Log 'summary.txt') -Append | Out-Host }
function Num([string]$s) { return [double]::Parse($s, $Inv) }
function F([double]$v, [string]$fmt) { return $v.ToString($fmt, $Inv) }

foreach ($f in $Model, $Corpus, (Join-Path $Bin 'charsiu_run.exe'), (Join-Path $Bin 'charsiu_ppl.exe')) {
    if (-not (Test-Path $f)) { Say "STOP: $f is missing"; exit 1 }
}
$Model = (Resolve-Path $Model).Path
$Corpus = (Resolve-Path $Corpus).Path
$text = [IO.File]::ReadAllText($Corpus)
$Prompt = Join-Path $Log 'prompt.txt'
[IO.File]::WriteAllText($Prompt, $text.Substring(0, [Math]::Min(1200, $text.Length)))

function Bound-Driver {
    if ($AssumeDriver) { return $AssumeDriver }
    $pd = Get-PnpDevice -InstanceId $Dev -ErrorAction SilentlyContinue
    if (-not $pd -or "$($pd.Status)" -ne 'OK') { return '' }
    $sp = Get-PnpDeviceProperty -InstanceId $Dev -KeyName 'DEVPKEY_Device_Service' -ErrorAction SilentlyContinue
    switch ("$($sp.Data)") { 'rknpu' { return 'kmdf' } 'rknpumcdm' { return 'mcdm' } default { return '' } }
}

$ArmEnv = @{
    'now'     = @{}
    'before'  = @{ CHARSIU_NPU3588_CPU_SDOT = '0'; CHARSIU_CPU_SDOT = '0'; CHARSIU_WIN_SYSFS = '0'; CHARSIU_MCDM_CACHED = '0' }
    'no-sdot' = @{ CHARSIU_NPU3588_CPU_SDOT = '0'; CHARSIU_CPU_SDOT = '0' }
    'no-pin'  = @{ CHARSIU_WIN_SYSFS = '0' }
    'uncached' = @{ CHARSIU_MCDM_CACHED = '0' }
}
$ArmOrder = @('before', 'no-sdot', 'no-pin', 'now', 'uncached')
$McdmOnly = @('uncached')
$Arms = @($Arms | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
foreach ($a in $Arms) { if ($ArmOrder -notcontains $a) { Say "STOP: no arm '$a' (one of $($ArmOrder -join ', '))"; exit 1 } }

# The clock of the big cores, measured: a chain of one-cycle operations that
# each need the one before. Windows' own number says what it asked for, not
# what the core runs at.
$ClockSrc = @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
public static class NpuBenchClock
{
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentThread();
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern UIntPtr SetThreadAffinityMask(IntPtr t, UIntPtr mask);
    [DllImport("kernel32.dll")] static extern bool GetSystemCpuSetInformation(byte[] b, int len, out int ret, IntPtr p, int f);
    [DllImport("powrprof.dll")] static extern int CallNtPowerInformation(int level, IntPtr i, int il, byte[] o, int ol);
    public static int[] Big()
    {
        int need, top = -1;
        List<int> l = new List<int>();
        GetSystemCpuSetInformation(null, 0, out need, GetCurrentProcess(), 0);
        byte[] b = new byte[need];
        if (!GetSystemCpuSetInformation(b, need, out need, GetCurrentProcess(), 0)) return l.ToArray();
        for (int o = 0; o < need; o += BitConverter.ToInt32(b, o))
        {
            if (b[o + 18] > top) { top = b[o + 18]; l.Clear(); }
            if (b[o + 18] == top) l.Add(b[o + 14]);
        }
        return l.ToArray();
    }
    public static int FullMhz(int cpu)
    {
        byte[] b = new byte[Environment.ProcessorCount * 24];
        return CallNtPowerInformation(11, IntPtr.Zero, 0, b, b.Length) == 0 ? BitConverter.ToInt32(b, cpu * 24 + 4) : 0;
    }
    static ulong sink;
    [MethodImpl(MethodImplOptions.NoInlining)]
    static ulong Chain(int n, ulong a, ulong b)
    {
        ulong x = a;
        for (; n > 0; n--)
        {
            CHAIN
        }
        return x;
    }
    public static int Mhz(int cpu, int ms)
    {
        List<double> l = new List<double>();
        Thread t = new Thread(delegate()
        {
            Thread.BeginThreadAffinity();
            SetThreadAffinityMask(GetCurrentThread(), (UIntPtr)(1UL << cpu));
            Stopwatch w = Stopwatch.StartNew();
            while (w.ElapsedMilliseconds < ms)
            {
                long s = Stopwatch.GetTimestamp();
                sink += Chain(2000, (ulong)s, 0x9E3779B97F4A7C15UL);
                double us = (Stopwatch.GetTimestamp() - s) * 1e6 / Stopwatch.Frequency;
                if (w.ElapsedMilliseconds > ms / 2) l.Add(2000 * 128 / us);
            }
        });
        t.Start();
        t.Join();
        if (l.Count == 0) return 0;
        l.Sort();
        return (int)l[l.Count / 2];
    }
}
'@
$BigCores = @()
$FullMhz = 0
try {
    if (-not ('NpuBenchClock' -as [type])) { Add-Type -TypeDefinition ($ClockSrc.Replace('CHAIN', 'x^=a;x+=b;' * 64)) }
    $BigCores = @([NpuBenchClock]::Big())
    if ($BigCores.Count) { $FullMhz = [NpuBenchClock]::FullMhz($BigCores[0]) }
} catch { Say "the CPU clock is not measured: $($_.Exception.Message)" }

# The slowest big core, MHz (0: not measured). RK3588's two big clusters have a clock each.
function Cpu-Mhz {
    $lo = 0
    foreach ($c in $BigCores) {
        $m = [NpuBenchClock]::Mhz($c, 120)
        if ($m -gt 0 -and ($lo -eq 0 -or $m -lt $lo)) { $lo = $m }
    }
    return $lo
}
function Cpu-Bad([double]$a, [double]$b) {
    if ($a -le 0 -or $b -le 0) { return $false }
    return ([Math]::Abs($a - $b) -gt 0.1 * [Math]::Max($a, $b)) -or ($FullMhz -gt 0 -and [Math]::Min($a, $b) -lt 0.75 * $FullMhz)
}
function Cpu-Low([double]$m) { return $m -gt 0 -and $FullMhz -gt 0 -and $m -lt 0.75 * $FullMhz }
# Are the big cores stuck at a low clock? Asked twice, 5 s apart.
$script:Stuck = $false
function Cpu-Stuck {
    if ($KeepGoing -or -not (Cpu-Low (Cpu-Mhz))) { return $false }
    Start-Sleep -Seconds 5
    $m = Cpu-Mhz
    if (-not (Cpu-Low $m)) { return $false }
    $script:Stuck = $true
    Say "STOP: the big cores are stuck at $m of $FullMhz MHz, so more runs would only be marked. Restart Windows and run this again (-KeepGoing measures anyway)"
    return $true
}
# A column that older result files do not have.
function Col($row, [string]$name) {
    $p = $row.PSObject.Properties[$name]
    if ($p -and "$($p.Value)" -ne '') { return Num "$($p.Value)" }
    return 0.0
}

function Quote-Arg([string]$s) {
    if ($s -ne '' -and $s -notmatch '[\s"]') { return $s }
    return '"' + ($s -replace '(\\*)"', '$1$1\"' -replace '(\\+)$', '$1$1') + '"'
}

function Run([string]$exe, [string[]]$a, [hashtable]$envs, [string]$file) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $Bin $exe
    $psi.Arguments = (@($a) | ForEach-Object { Quote-Arg $_ }) -join ' '
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $Log
    foreach ($k in @($psi.EnvironmentVariables.Keys)) { if ($k -like 'CHARSIU_*') { $psi.EnvironmentVariables.Remove($k) } }
    foreach ($k in $envs.Keys) { $psi.EnvironmentVariables[$k] = $envs[$k] }
    $p = [System.Diagnostics.Process]::Start($psi)
    $so = $p.StandardOutput.ReadToEndAsync()
    $se = $p.StandardError.ReadToEndAsync()
    $p.WaitForExit()
    $all = $so.Result + $se.Result
    [IO.File]::WriteAllText($file, $all)
    return [pscustomobject]@{ Code = $p.ExitCode; Text = $all; Stdout = $so.Result }
}

function Env-Of([string]$drv, [string]$arm) {
    $e = @{
        CHARSIU_KV16 = '0'; CHARSIU_ATTN_PV_FMA = '0'; CHARSIU_NPU3588_LATTN = '0'
        CHARSIU_NPU_QUANT = '1'; CHARSIU_NPU_W4V = '0'; CHARSIU_NPU3588_W4 = '0'
        CHARSIU_NPU = '1'; CHARSIU_NPU3588_CORES = '3'; CHARSIU_RKNPU_STATS = '1'
        CHARSIU_NPU_TRANSPORT = $drv
    }
    foreach ($k in $ArmEnv[$arm].Keys) { $e[$k] = $ArmEnv[$arm][$k] }
    return $e
}

# The last match's first group as a number, or 0.
function Last([string]$t, [string]$re) {
    $m = [regex]::Matches($t, $re)
    if (-not $m.Count) { return 0.0 }
    return Num $m[$m.Count - 1].Groups[1].Value
}

$script:Prof = @()
function Bench([string]$drv) {
    $list = @($ArmOrder | Where-Object { ($McdmOnly -notcontains $_ -or $drv -eq 'mcdm') -and (-not $Arms.Count -or $Arms -contains $_) })
    if (-not $list.Count) { return }
    Say "== ${drv}: $($list -join ', '); $Reps runs each, $Tokens tokens; big cores at $(Cpu-Mhz) of $FullMhz MHz"
    if (Cpu-Stuck) { return }
    $low = 0        # runs in a row at a low clock
    $exact = @{}
    $script:Hot = 0.0       # the driver counts drops since its start
    foreach ($arm in $list) {
        $r = Run 'charsiu_ppl.exe' @($Model, $Corpus, '-n', '64') (Env-Of $drv $arm) (Join-Path $Log "ppl-$drv-$arm.txt")
        $h = [regex]::Matches($r.Text, 'logits fnv64 ([0-9a-f]{16})')
        $hv = if ($h.Count) { $h[$h.Count - 1].Groups[1].Value } else { 'none' }
        $c = [regex]::Matches($r.Text, 'charsiu: rk3588 NPU: (\d+) calls.* (\d+) refused to the CPU')
        $npu = $c.Count -and [int]$c[$c.Count - 1].Groups[1].Value -gt 0 -and [int]$c[$c.Count - 1].Groups[2].Value -eq 0
        $script:Hot = Last $r.Text 'clock: NPU at [^\n]* (\d+) drops for heat'
        $exact[$arm] = ($r.Code -eq 0 -and $hv -eq $Want -and $npu)
        if (-not $exact[$arm]) { Say "  $arm FAIL: exit $($r.Code), fnv64 $hv, on the NPU: $([bool]$npu)" }
    }
    $rows = @()
    :reps for ($i = 1; $i -le $Reps; $i++) {
        $order = @($list)
        if ($i % 2 -eq 0) { [array]::Reverse($order) }
        foreach ($arm in $order) {
            $mhz0 = Cpu-Mhz
            $r = Run 'charsiu_run.exe' @($Model, '-f', $Prompt, '-n', "$Tokens", '--ignore-eos', '-c', '1024', '-t', '4') (Env-Of $drv $arm) (Join-Path $Log "run-$drv-$arm-$i.txt")
            $mhz1 = Cpu-Mhz
            $hot0 = $script:Hot
            $script:Hot = Last $r.Text 'clock: NPU at [^\n]* (\d+) drops for heat'
            $body = ("$($r.Stdout)" -split "`n" | Where-Object { $_ -notmatch 'tok/s|^\[' }) -join "`n"
            $md5 = [BitConverter]::ToString([Security.Cryptography.MD5]::Create().ComputeHash([Text.Encoding]::UTF8.GetBytes($body))).Replace('-', '').Substring(0, 8)
            # the driver's part of a Render, averaged over the three devices
            $rm = [regex]::Matches($r.Text, 'rknpumcdm stages: [1-9]\d* jobs, .*?Render call [0-9.]+ \(driver ([0-9.]+)\)')
            $rs = 0.0
            foreach ($m in $rm) { $rs += Num $m.Groups[1].Value }
            $row = [pscustomobject]@{
                stamp = $Stamp; driver = $drv; arm = $arm; rep = $i; rc = $r.Code; exact = $exact[$arm]; md5 = $md5
                prompt = F (Last $r.Text 'prompt \d+ tok in \d+ ms, ([0-9.]+) tok/s') '0.##'
                gen = F (Last $r.Text 'gen \d+ tok in \d+ ms, ([0-9.]+) tok/s') '0.##'
                cpu_us = F (Last $r.Text 'CPU share of decode calls.* ([0-9.]+) us a call') '0.#'
                render_us = F $(if ($rm.Count) { $rs / $rm.Count } else { 0.0 }) '0.#'
                mhz = F (Last $r.Text 'charsiu rknpu clock: NPU at (\d+) MHz') '0'
                hot = F ((Last $r.Text 'clock: NPU at [^\n]* (\d+) drops for heat') - $hot0) '0'
                sdot = [int]($r.Text -match 'CPU share of decode calls [^\n]*[^o] SDOT\)')
                pinned = [int]($r.Text -match 'on the fast ones')
                cpu_mhz0 = $mhz0
                cpu_mhz1 = $mhz1
                cpu_bad = [int](Cpu-Bad $mhz0 $mhz1)
            }
            if ($row.cpu_bad) { Say "  $arm rep ${i}: the big cores ran at $mhz0 MHz before and $mhz1 MHz after (full $FullMhz): this run is marked" }
            if ($drv -eq 'mcdm' -and @('before', 'uncached') -notcontains $arm -and $r.Text -notmatch 'heaps cached') { Say "  $arm rep ${i}: cached heaps are NOT on (run-$drv-$arm-$i.txt says why)" }
            if ((Num $row.gen) -le 0) { Say "  $arm rep ${i}: no speed line, exit $($r.Code) (run-$drv-$arm-$i.txt)" }
            $rows += $row
            if ((Cpu-Low $mhz0) -and (Cpu-Low $mhz1)) { $low++ } else { $low = 0 }
            if ($low -ge 3) {
                if (Cpu-Stuck) { break reps }
                $low = 0
            }
        }
    }
    # results of an older version of this script: give them the new columns
    if (Test-Path $Csv) {
        $have = @((Get-Content $Csv -TotalCount 1) -split ',' | ForEach-Object { $_.Trim('"') })
        if ($rows.Count -and @($rows[0].PSObject.Properties.Name | Where-Object { $have -notcontains $_ }).Count) {
            $old = @(Import-Csv $Csv)
            $old | Select-Object -Property @($rows[0].PSObject.Properties.Name) | Export-Csv -NoTypeInformation -Encoding ASCII -Path $Csv
        }
    }
    $rows | Export-Csv -NoTypeInformation -Encoding ASCII -Append -Path $Csv
    $t = @($rows | ForEach-Object { $_.md5 } | Sort-Object -Unique)
    if ($t.Count -ne 1) { Say "  TEXT DIFFERS between runs: $($t -join ' ')" }
    if ($script:Stuck) { return }
    foreach ($arm in $list) {
        $bad = @($rows | Where-Object { $_.arm -eq $arm -and (($arm -in 'now', 'uncached') -and (-not $_.sdot -or -not $_.pinned)) })
        if ($bad.Count) { Say "  ${arm}: SDOT or pinning is NOT on in $($bad.Count) run(s): see 'charsiu: CPUs' and 'CPU share' in run-$drv-$arm-1.txt" }
        $e = Env-Of $drv $arm
        $e['CHARSIU_NPU3588_PROF'] = '1'
        $r = Run 'charsiu_run.exe' @($Model, '-f', $Prompt, '-n', "$Tokens", '--ignore-eos', '-c', '1024', '-t', '4') $e (Join-Path $Log "prof-$drv-$arm.txt")
        $m = [regex]::Matches($r.Text, 'prep [0-9.]+, [^\r\n]*?submit [0-9.]+, wait [0-9.]+, sums\+fini [0-9.]+ \(\d+ calls\)')
        if ($m.Count) {
            $script:Prof += "  $drv ${arm}: $($m[$m.Count - 1].Value)"
        }
        # MCDM: where a job's time goes, core 0's device
        foreach ($re in 'rknpumcdm stages: [1-9]\d* jobs, [^\r\n]*', 'rknpumcdm cached heaps: [^\r\n]*') {
            $m = [regex]::Match($r.Text, $re)
            if ($m.Success) { $script:Prof += "    $($m.Value)" }
        }
    }
}

$sw = Join-Path $Here 'npu-driver.ps1'
if ($Both) {
    if (-not $AssumeDriver -and -not (Test-Path $sw)) { Say "STOP: -Both needs $sw"; exit 1 }
    foreach ($d in 'kmdf', 'mcdm') {
        if ($AssumeDriver) { $AssumeDriver = $d }
        else {
            & $sw -Use $d -KmdfInf $KmdfInf -McdmInf $McdmInf | Out-File (Join-Path $Log "switch-$d.txt")
            if ((Bound-Driver) -ne $d) {
                Say "STOP: the NPU is not on $d (switch-$d.txt). Restart Windows, run npu-driver.ps1 -Use $d, then this script without -Both"
                exit 2
            }
        }
        Bench $d
    }
} else {
    $d = Bound-Driver
    if (-not $d) { Say "STOP: no NPU driver is running on $Dev (npu-driver.ps1 -Use show)"; exit 1 }
    Bench $d
}

# ---- the table: the newest run of each driver and arm
$sum = [ordered]@{}
$every = @(if (Test-Path $Csv) { Import-Csv $Csv })
foreach ($d in 'kmdf', 'mcdm') {
    foreach ($arm in $ArmOrder) {
        $g = @($every | Where-Object { $_.driver -eq $d -and $_.arm -eq $arm })
        if (-not $g.Count) { continue }
        $last = @($g | Sort-Object stamp)[-1].stamp
        $g = @($g | Where-Object { $_.stamp -eq $last -and $_.rc -eq '0' -and (Num $_.gen) -gt 0 })
        if (-not $g.Count) { continue }
        $clean = @($g | Where-Object { (Col $_ 'cpu_bad') -eq 0 })
        $mark = if ($clean.Count -eq $g.Count) { '' } elseif ($clean.Count) { " !$($g.Count - $clean.Count)" } else { ' !all' }
        if ($clean.Count) { $g = $clean }
        $col = @{}
        $cm = @($g | ForEach-Object { Col $_ 'cpu_mhz0'; Col $_ 'cpu_mhz1' } | Where-Object { $_ -gt 0 } | Sort-Object)
        $cpumhz = if ($cm.Count) { "$(F $cm[0] '0')..$(F $cm[-1] '0')$mark" } else { '-' }
        foreach ($c in 'prompt', 'gen', 'cpu_us', 'render_us', 'mhz', 'hot') {
            $v = @($g | ForEach-Object { Col $_ $c } | Sort-Object)
            $col[$c] = @($v[[int][Math]::Floor(($v.Count - 1) / 2)], $v[0], $v[-1])
        }
        $sum["$d $arm"] = @{ d = $d; arm = $arm; n = $g.Count; c = $col; cpumhz = $cpumhz; marked = (-not $clean.Count); exact = "$($g[0].exact)"; md5 = (@($g | ForEach-Object { $_.md5 } | Sort-Object -Unique) -join '+') }
    }
}
Say ''
Say ('{0,-5} {1,-8} {8,7} {2,-24} {3,-22} {4,8} {5,8} {6,9} {9,-16} {7}' -f 'drv', 'arm', 'prompt tok/s (min..max)', 'decode tok/s (min..max)', 'ms/tok', 'CPU us', 'render us', 'exact, text', 'NPU MHz', 'CPU MHz')
foreach ($k in $sum.Keys) {
    $s = $sum[$k]; $p = $s.c['prompt']; $g = $s.c['gen']
    $mhz = if ($s.c['mhz'][0] -gt 0) { "$(F $s.c['mhz'][0] '0')$(if ($s.c['hot'][2] -gt 0) { '*' })" } else { '-' }
    Say ('{0,-5} {1,-8} {8,7} {2,-24} {3,-22} {4,8} {5,8} {6,9} {9,-16} {7}' -f $s.d, $s.arm,
        "$(F $p[0] '0.0') ($(F $p[1] '0.0')..$(F $p[2] '0.0'))", "$(F $g[0] '0.00') ($(F $g[1] '0.00')..$(F $g[2] '0.00'))",
        (F (1000.0 / $g[0]) '0.0'), (F $s.c['cpu_us'][0] '0'), $(if ($s.d -eq 'mcdm') { F $s.c['render_us'][0] '0.0' } else { '-' }), "$($s.exact), $($s.md5)", $mhz, $s.cpumhz)
}
function Versus([string]$a, [string]$b) {
    if (-not $sum.Contains($a) -or -not $sum.Contains($b)) { return }
    if ($sum[$a].marked -ne $sum[$b].marked) {
        Say "  $a vs ${b}: not compared, the CPU clocks differ ($($sum[$a].cpumhz) and $($sum[$b].cpumhz) MHz)"
        return
    }
    $o = @()
    foreach ($c in 'prompt', 'gen') {
        $x = $sum[$a].c[$c]; $y = $sum[$b].c[$c]
        if ($y[0] -le 0) { continue }
        $pc = 100.0 * ($x[0] - $y[0]) / $y[0]
        $clear = $x[1] -gt $y[2] -or $x[2] -lt $y[1]
        $o += "$(if ($c -eq 'gen') { 'decode' } else { $c }) $(F $pc '+0.0;-0.0;0.0')%$(if (-not $clear) { ' (ranges overlap)' })"
    }
    Say "  $a vs ${b}: $($o -join ', ')$(if ($sum[$a].marked) { ' (both only from marked runs)' })"
}
foreach ($d in 'kmdf', 'mcdm') { foreach ($arm in 'now', 'no-sdot', 'no-pin') { Versus "$d $arm" "$d before" } }
Versus 'mcdm now' 'mcdm uncached'
Versus 'mcdm before' 'kmdf before'
Versus 'mcdm now' 'kmdf now'
if ($script:Prof.Count) {
    Say "  charsiu's profile, us a decode call, one run each (see prof-*.txt):"
    $script:Prof | ForEach-Object { Say $_ }
}
Say "logs: $Log"
$fail = @($sum.Keys | Where-Object { $sum[$_].exact -ne 'True' })
if ($fail.Count) { Say "NOT EXACT: $($fail -join ', ')"; exit 1 }
if ($script:Stuck) { Say 'STOPPED EARLY: the CPU clock was stuck; restart Windows and run this again'; exit 3 }
exit 0
