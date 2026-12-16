# mcdm-bench.ps1 - M3 on the board: charsiu over KMDF against charsiu over
# MCDM, the same model and gates as day-one.ps1, one command per driver
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File mcdm-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf
#
# Run it once with rknpu.sys bound and once with rknpumcdm.sys bound
# (npu-driver.ps1 switches), with the same -Out folder: each run adds its
# rows to results.csv there, and once both drivers have rows it prints the
# comparison and the M3 verdict. It runs only the arms of the driver that
# is bound and says which one that is; -Expect kmdf or mcdm makes it refuse
# (exit 3) when the other one is.
#
# Arms (CHARSIU_NPU_TRANSPORT pins the path; nothing else from the
# environment reaches them):
#
#   kmdf             rknpu.sys, as day-one.ps1
#   kmdf-async       the same, CHARSIU_RKNPU_ASYNC=1 (SUBMIT threads)
#   mcdm             rknpumcdm.sys, the Render path as M2 left it
#   mcdm-fast        CHARSIU_MCDM_FAST=1: queued SUBMITs, lazy signal, auto spin
#   mcdm-fast-async  the same with the SUBMIT threads
#
# Each arm: charsiu_ppl -n 64 on -Corpus, whose logits fnv64 must be
# 9363d6e93c06e3ac with NPU calls > 0 and 0 refused (day-one step 3), then
# -Reps runs of charsiu_run (a fixed prompt from the corpus, -n -Tokens
# --ignore-eos, greedy), interleaved across arms, whose text must agree.
# During the first speed run of each MCDM arm the GPU Engine counters of the
# NPU adapter are sampled: every core engine must show work. With rknpumcdm
# bound, two npumcdmtest burns run at once at the end (two processes on the
# NPU in physical mode; -NoMulti skips it).
#
# Out\summary-<driver>.txt has every row; results.csv every run's. Windows
# PowerShell 5.1 and PowerShell 7. Run as administrator.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only

param(
    [Parameter(Mandatory = $true)][string]$Model,
    [string]$Corpus = '',
    [int]$Cores = 3,
    [int]$Reps = 3,
    [int]$Tokens = 64,
    [string]$Bin = '',
    [string]$Out = '.\mcdm-bench',
    [ValidateSet('', 'kmdf', 'mcdm')][string]$Expect = '',
    [string[]]$Arms = @(),
    [switch]$NoMulti
)

$ErrorActionPreference = 'Continue'
$Here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
if (-not $Bin) { $Bin = $Here }
if (-not $Corpus) { $Corpus = Join-Path $Here 'long.txt' }
$Want = '9363d6e93c06e3ac'
$Dev = 'ACPI\RKCP3588\0'
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$Stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$Log = Join-Path $Out "log-$Stamp"
New-Item -ItemType Directory -Force -Path $Log | Out-Null

function Say([string]$t) { $t | Tee-Object -FilePath (Join-Path $Log 'summary.txt') -Append }

# ---- which driver is bound
$svc = ''
$pd = Get-PnpDevice -InstanceId $Dev -ErrorAction SilentlyContinue
if ($pd) {
    $sp = Get-PnpDeviceProperty -InstanceId $Dev -KeyName 'DEVPKEY_Device_Service' -ErrorAction SilentlyContinue
    if ($sp -and $sp.Data) { $svc = "$($sp.Data)" }
}
$driver = switch ($svc) { 'rknpu' { 'kmdf' } 'rknpumcdm' { 'mcdm' } default { '' } }
if (-not $driver -or "$($pd.Status)" -ne 'OK') {
    Say "STOP: no NPU driver running on $Dev (service '$svc', status '$($pd.Status)'): npu-driver.ps1 -Use show"
    exit 1
}
Say "active NPU driver: $svc ($driver), status OK; arms of the other driver are skipped"
if ($Expect -and $Expect -ne $driver) {
    Say "REFUSED: -Expect $Expect, but $svc is bound. Switch first: npu-driver.ps1 -Use $Expect"
    exit 3
}

$all = [ordered]@{
    'kmdf'            = @{ drv = 'kmdf'; env = @{ CHARSIU_NPU_TRANSPORT = 'kmdf' } }
    'kmdf-async'      = @{ drv = 'kmdf'; env = @{ CHARSIU_NPU_TRANSPORT = 'kmdf'; CHARSIU_RKNPU_ASYNC = '1' } }
    'mcdm'            = @{ drv = 'mcdm'; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm' } }
    'mcdm-fast'       = @{ drv = 'mcdm'; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm'; CHARSIU_MCDM_FAST = '1' } }
    'mcdm-fast-async' = @{ drv = 'mcdm'; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm'; CHARSIU_MCDM_FAST = '1'; CHARSIU_RKNPU_ASYNC = '1' } }
}
$run = @()
foreach ($k in $all.Keys) {
    if ($Arms.Count -and $Arms -notcontains $k) { continue }
    if ($all[$k].drv -ne $driver) { Say "  skip ${k}: needs the $($all[$k].drv) driver bound"; continue }
    $run += $k
}
if (-not $run.Count) { Say 'STOP: no arm for this driver'; exit 1 }

# ---- inputs
if (-not (Test-Path $Model)) { Say "STOP: no model at $Model"; exit 1 }
if (-not (Test-Path $Corpus)) { Say "STOP: no corpus at $Corpus"; exit 1 }
foreach ($e in 'charsiu_ppl.exe', 'charsiu_run.exe') {
    if (-not (Test-Path (Join-Path $Bin $e))) { Say "STOP: no $e in $Bin"; exit 1 }
}
$text = [IO.File]::ReadAllText($Corpus)
$prompt = Join-Path $Log 'prompt.txt'
[IO.File]::WriteAllText($prompt, $text.Substring(0, [Math]::Min(1200, $text.Length)))

# One argument as the C runtime splits a command line back into argv.
function Quote-Arg([string]$s) {
    if ($s -ne '' -and $s -notmatch '[\s"]') { return $s }
    $r = '"'; $bs = 0
    foreach ($ch in $s.ToCharArray()) {
        if ($ch -eq [char]'\') { $bs++; continue }
        if ($ch -eq [char]'"') { $r += ('\' * ($bs * 2 + 1)) + '"'; $bs = 0; continue }
        $r += ('\' * $bs) + $ch; $bs = 0
    }
    return $r + ('\' * ($bs * 2)) + '"'
}

# The NPU adapter's GPU Engine instances, by its LUID (the driver's trace).
$luid = $null
if ($driver -eq 'mcdm') {
    $rk = "HKLM:\SYSTEM\CurrentControlSet\Enum\$Dev\Device Parameters\rknpumcdm"
    $lo = (Get-ItemProperty -Path $rk -Name AdapterLuidLow -ErrorAction SilentlyContinue).AdapterLuidLow
    $hi = (Get-ItemProperty -Path $rk -Name AdapterLuidHigh -ErrorAction SilentlyContinue).AdapterLuidHigh
    if ($null -ne $lo -and $null -ne $hi) { $luid = ('luid_0x{0:X8}_0x{1:X8}' -f $hi, $lo) }
}

# Run one program with the arm's environment; stdout + stderr into $out.
# With $sample, the NPU's engine utilisation once a second while it runs.
function Run([string]$exe, [string[]]$a, [hashtable]$envs, [string]$out, [bool]$sample) {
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
    $eng = @{}
    while (-not $p.HasExited) {
        if ($sample -and $luid) {
            $c = Get-Counter "\GPU Engine(*$luid*)\Utilization Percentage" -ErrorAction SilentlyContinue
            if ($c) {
                foreach ($s in $c.CounterSamples) {
                    # one instance a process and node: node N is eng_N (0..2 the cores, 3 paging)
                    if ($s.InstanceName -notmatch '_eng_(\d+)_') { continue }
                    $n = "eng$($Matches[1])"
                    if (-not $eng.ContainsKey($n)) { $eng[$n] = 0.0 }
                    if ($s.CookedValue -gt $eng[$n]) { $eng[$n] = $s.CookedValue }
                }
            }
        } else {
            Start-Sleep -Milliseconds 200
        }
    }
    $p.WaitForExit()
    [IO.File]::WriteAllText($out, $so.Result + $se.Result)
    return [pscustomobject]@{ Code = $p.ExitCode; Engines = $eng; Stdout = $so.Result }
}

$base = @{
    CHARSIU_KV16 = '0'; CHARSIU_ATTN_PV_FMA = '0'; CHARSIU_NPU3588_LATTN = '0'
    CHARSIU_NPU_QUANT = '1'; CHARSIU_NPU_W4V = '0'; CHARSIU_NPU3588_W4 = '0'
    CHARSIU_NPU = '1'; CHARSIU_NPU3588_CORES = "$Cores"; CHARSIU_RKNPU_STATS = '1'
}
function Arm-Env([string]$arm) { $e = $base.Clone(); foreach ($k in $all[$arm].env.Keys) { $e[$k] = $all[$arm].env[$k] }; return $e }

function Calls([string]$t) {
    $m = [regex]::Matches($t, 'charsiu: rk3588 NPU: (\d+) calls.* (\d+) refused to the CPU')
    if ($m.Count) { return @([int]$m[$m.Count - 1].Groups[1].Value, [int]$m[$m.Count - 1].Groups[2].Value) }
    return @(0, -1)
}

# ---- correctness, every arm
$ok = @{}
Say "== logits fnv64 against $Want, $Cores core(s)"
foreach ($arm in $run) {
    $o = Join-Path $Log "ppl-$arm.txt"
    $r = Run 'charsiu_ppl.exe' @($Model, $Corpus, '-n', '64') (Arm-Env $arm) $o $false
    $t = [IO.File]::ReadAllText($o)
    $h = [regex]::Matches($t, 'logits fnv64 ([0-9a-f]{16})')
    $hv = if ($h.Count) { $h[$h.Count - 1].Groups[1].Value } else { 'none' }
    $cr = Calls $t
    $bad = $t -match 'OFF after a failure|TIMED OUT|IOMMU FAULT|DMA ERROR|SUBMIT of .* failed'
    $ok[$arm] = ($r.Code -eq 0 -and $hv -eq $Want -and $cr[0] -gt 0 -and $cr[1] -eq 0 -and -not $bad)
    Say ("  {0,-16} {1} fnv64 {2}, {3} NPU calls, {4} refused{5}" -f $arm, $(if ($ok[$arm]) { 'PASS' } else { 'FAIL' }), $hv, $cr[0], $cr[1], $(if ($bad) { ', a job failed' } else { '' }))
}

# ---- speed, interleaved
$rows = @()
Say "== charsiu_run, $Tokens tokens, $Reps rep(s)"
for ($i = 1; $i -le $Reps; $i++) {
    foreach ($arm in $run) {
        $o = Join-Path $Log "run-$arm-$i.txt"
        $r = Run 'charsiu_run.exe' @($Model, '-f', $prompt, '-n', "$Tokens", '--ignore-eos', '-c', '1024', '-t', '4') (Arm-Env $arm) $o ($i -eq 1 -and $driver -eq 'mcdm')
        $t = [IO.File]::ReadAllText($o)
        $mp = [regex]::Match($t, 'prompt (\d+) tok in (\d+) ms, ([0-9.]+) tok/s')
        $mg = [regex]::Match($t, 'gen (\d+) tok in (\d+) ms, ([0-9.]+) tok/s')
        $ms = [regex]::Matches($t, 'rknpumcdm stages: (\d+) jobs, .*of it overhead ([0-9.]+)')
        $ov = 0.0; $nj = 0
        foreach ($m in $ms) { $nj += [int]$m.Groups[1].Value; $ov += [int]$m.Groups[1].Value * [double]$m.Groups[2].Value }
        # the generated text: stdout less its timing lines
        $body = ("$($r.Stdout)" -split "`n" | Where-Object { $_ -notmatch 'tok/s|^\[' }) -join "`n"
        $md5 = [BitConverter]::ToString([Security.Cryptography.MD5]::Create().ComputeHash([Text.Encoding]::UTF8.GetBytes($body))).Replace('-', '').Substring(0, 8)
        $cr = Calls $t
        $eng = ''
        if ($r.Engines.Count) { $eng = (($r.Engines.Keys | Sort-Object | ForEach-Object { '{0}={1:N0}%' -f $_, $r.Engines[$_] }) -join ' ') }
        $row = [pscustomobject]@{
            stamp = $Stamp; driver = $driver; arm = $arm; rep = $i; rc = $r.Code; exact = $ok[$arm]
            prompt_tok = if ($mp.Success) { [int]$mp.Groups[1].Value } else { 0 }
            prompt_tok_s = if ($mp.Success) { [double]$mp.Groups[3].Value } else { 0 }
            gen_tok_s = if ($mg.Success) { [double]$mg.Groups[3].Value } else { 0 }
            calls = $cr[0]; refused = $cr[1]
            overhead_us = if ($nj) { [Math]::Round($ov / $nj, 1) } else { '' }
            md5 = $md5; engines = $eng
        }
        $rows += $row
        Say ("  {0,-16} rep {1}: prompt {2} tok/s, gen {3} tok/s, {4} calls{5}{6}" -f $arm, $i, $row.prompt_tok_s, $row.gen_tok_s, $row.calls,
            $(if ($row.overhead_us -ne '') { ", overhead $($row.overhead_us) us a job" } else { '' }), $(if ($eng) { ", engines max $eng" } else { '' }))
    }
}
$csv = Join-Path $Out 'results.csv'
$rows | Export-Csv -NoTypeInformation -Encoding ASCII -Append -Path $csv
$rows | Format-Table -AutoSize | Out-String -Width 300 | Set-Content -Encoding ASCII (Join-Path $Out "summary-$driver.txt")

$texts = @($rows | ForEach-Object md5 | Sort-Object -Unique)
Say ("text: {0} distinct over {1} runs{2}" -f $texts.Count, $rows.Count, $(if ($texts.Count -eq 1) { ' (all agree)' } else { ' (DIFFERENT)' }))

# Three engines busy: every core engine of the NPU showed work in some MCDM arm.
if ($driver -eq 'mcdm') {
    if (-not $luid) { Say 'engines: no AdapterLuidLow/High in the driver trace, not sampled' }
    else {
        $seen = @{}
        foreach ($r in $rows) { if ($r.engines) { foreach ($p in $r.engines -split ' ') { if ($p -match '^(.+)=([0-9]+)%$' -and [int]$Matches[2] -gt 0) { $seen[$Matches[1]] = 1 } } } }
        $cores = @($seen.Keys | Where-Object { $_ -match '^eng([0-9]+)$' -and [int]$Matches[1] -lt 3 } | Sort-Object)
        Say ("engines: {0} core engine(s) busy ({1}){2}" -f $cores.Count, ($cores -join ', '), $(if ($cores.Count -ge $Cores) { ' PASS' } else { ' FAIL' }))
    }
}

# Two processes at once (physical mode), MCDM only.
if ($driver -eq 'mcdm' -and -not $NoMulti) {
    $t = Join-Path $Bin 'npumcdmtest.exe'
    if (-not (Test-Path $t)) { Say 'multi-process: no npumcdmtest.exe, skipped' }
    else {
        Say '== two npumcdmtest burns at once (20 s)'
        $p1 = Start-Process -FilePath $t -ArgumentList 'burn', '20' -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $Log 'multi-1.txt')
        $p2 = Start-Process -FilePath $t -ArgumentList 'burn', '20' -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $Log 'multi-2.txt')
        $p1.WaitForExit(); $p2.WaitForExit()
        $m1 = Select-String -Path (Join-Path $Log 'multi-1.txt') -Pattern 'RESULT: burn PASS' -Quiet
        $m2 = Select-String -Path (Join-Path $Log 'multi-2.txt') -Pattern 'RESULT: burn PASS' -Quiet
        Say ("multi-process: {0}" -f $(if ($m1 -and $m2) { 'PASS (both burns exact)' } else { "FAIL (exit $($p1.ExitCode), $($p2.ExitCode); multi-1.txt, multi-2.txt)" }))
    }
}

# ---- the comparison, once both drivers have rows in results.csv
function Median($v) { $s = @($v | Sort-Object); if (-not $s.Count) { return 0 }; return $s[[int][Math]::Floor(($s.Count - 1) / 2)] }
$every = @(Import-Csv $csv)
$med = @{}
foreach ($g in ($every | Group-Object arm)) {
    $last = ($g.Group | Sort-Object stamp | Select-Object -Last 1).stamp     # the newest run of each arm
    $gr = @($g.Group | Where-Object { $_.stamp -eq $last -and $_.rc -eq '0' })
    $med[$g.Name] = [pscustomobject]@{
        arm = $g.Name; exact = ($gr | Select-Object -First 1).exact
        prompt = Median ($gr | ForEach-Object { [double]$_.prompt_tok_s }); gen = Median ($gr | ForEach-Object { [double]$_.gen_tok_s })
        calls = Median ($gr | ForEach-Object { [int]$_.calls }); overhead = ($gr | Select-Object -First 1).overhead_us
    }
}
Say '== medians (newest run of each arm)'
foreach ($a in $all.Keys) { if ($med[$a]) { $m = $med[$a]; Say ("  {0,-16} prompt {1,7:N2} tok/s  gen {2,6:N2} tok/s  {3} calls  exact {4}{5}" -f $a, $m.prompt, $m.gen, $m.calls, $m.exact, $(if ($m.overhead) { "  overhead $($m.overhead) us a job" } else { '' })) } }
$k = $med['kmdf']
if ($k -and $k.gen -gt 0) {
    $best = $null
    foreach ($a in 'mcdm', 'mcdm-fast', 'mcdm-fast-async') {
        $m = $med[$a]
        if (-not $m -or $m.gen -le 0) { continue }
        $dp = 100.0 * ($m.prompt - $k.prompt) / [Math]::Max($k.prompt, 0.01)
        $dg = 100.0 * ($m.gen - $k.gen) / $k.gen
        $pass = ($m.exact -eq 'True' -and $dp -ge -5.0 -and $dg -ge -5.0)
        Say ("  {0,-16} vs kmdf: prompt {1:+0.0;-0.0}%, gen {2:+0.0;-0.0}% {3}" -f $a, $dp, $dg, $(if ($pass) { 'within 5%' } else { 'NOT within 5%' }))
        if ($pass -and -not $best) { $best = $a }
    }
    Say ("M3 speed: {0}" -f $(if ($best) { "PASS ($best within 5% of kmdf, exact)" } else { 'FAIL (no exact MCDM arm within 5% of kmdf)' }))
} else {
    Say 'M3 speed: needs a kmdf run in this -Out folder (switch to rknpu.sys and run again)'
}
Say "logs: $Log"
exit 0
