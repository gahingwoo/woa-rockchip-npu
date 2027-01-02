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
#   kmdf          rknpu.sys, as day-one.ps1
#   mcdm          rknpumcdm.sys, the Render path
#   mcdm-m3       mcdm with CHARSIU_MCDM_REWAIT=0: the 2026-12-17 run's
#                 transport, whose second WAIT a job said UNKNOWN (control)
#   mcdm-fast     CHARSIU_MCDM_FAST=1: queued SUBMITs, lazy signal, auto spin
#   mcdm-lean     mcdm-fast and CHARSIU_MCDM_ALIST=status (one heap a Render)
#   mcdm-async    mcdm-lean and CHARSIU_RKNPU_ASYNC=1: each device renders
#                 from a thread of its own, so a round's three Renders overlap
#   mcdm-hybrid   mcdm-lean and CHARSIU_MCDM_ESCAPE_TASKS=4: decode's jobs
#                 (2 to 4 tasks) by escape, the prompt's (5 to 16) by Render
#   mcdm-escape   every job by escape, in the heaps (ESCAPE_TASKS=64)
#   mcdm-m0       CHARSIU_NPU_TRANSPORT=mcdm-escape: M0, everything by
#                 escape in the driver's own buffers (a reference)
#
# Jobs that go by escape are not seen by dxgkrnl: the engine check counts
# only the Render arms.
#
# Each arm: charsiu_ppl -n 64 on -Corpus, whose logits fnv64 must be
# 9363d6e93c06e3ac with NPU calls > 0 and 0 refused (day-one step 3), then
# -Reps runs of charsiu_run (a fixed prompt from the corpus, -n -Tokens
# --ignore-eos, greedy), interleaved across arms, whose text must agree.
# During the first speed run of each MCDM arm the GPU Engine counters of the
# NPU adapter are sampled: every core engine must show work. With rknpumcdm
# bound, the one-process rule is checked at the end (-NoMulti skips it):
# while one charsiu_run holds the NPU, a second charsiu with
# CHARSIU_NPU_WAIT=0 must say the NPU is in use, and a third without it must
# wait and then run exact on the NPU.
#
# -Weights int8 (the default: CHARSIU_NPU3588_W4=0, CHARSIU_NPU_W4V=0, and
# the hash above), int4 (W4A8 forced, with MODEL.gguf.aclip when it is beside
# the model) or auto (charsiu's own rule), as in npu-bench.ps1. With int4 and
# auto there is no fixed hash: every arm must give one and the same, which is
# printed (-Want HASH asks for a value). Every line says which weights
# charsiu RAN. Asked for int4 and ran int8, or a call refused to the CPU in a
# speed run: the script exits 1.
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
    [ValidateSet('int8', 'int4', 'auto')][string]$Weights = 'int8',
    [string]$Want = '',
    [string[]]$Arms = @(),
    [switch]$NoMulti
)

$ErrorActionPreference = 'Continue'
$Here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
if (-not $Bin) { $Bin = $Here }
if (-not $Corpus) { $Corpus = Join-Path $Here 'long.txt' }
# Qwen3-0.6B-Q4_0 in int8, the first 64 tokens of long.txt (day-one step 3)
$Int8Hash = '9363d6e93c06e3ac'
if (-not $Want -and $Weights -eq 'int8') { $Want = $Int8Hash }
$Want = $Want.ToLower()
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
    'kmdf'        = @{ drv = 'kmdf'; render = $false; env = @{ CHARSIU_NPU_TRANSPORT = 'kmdf' } }
    'mcdm'        = @{ drv = 'mcdm'; render = $true; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm' } }
    'mcdm-m3'     = @{ drv = 'mcdm'; render = $true; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm'; CHARSIU_MCDM_REWAIT = '0' } }
    'mcdm-fast'   = @{ drv = 'mcdm'; render = $true; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm'; CHARSIU_MCDM_FAST = '1' } }
    'mcdm-lean'   = @{ drv = 'mcdm'; render = $true; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm'; CHARSIU_MCDM_FAST = '1'; CHARSIU_MCDM_ALIST = 'status' } }
    'mcdm-async'  = @{ drv = 'mcdm'; render = $true; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm'; CHARSIU_MCDM_FAST = '1'; CHARSIU_MCDM_ALIST = 'status'; CHARSIU_RKNPU_ASYNC = '1' } }
    'mcdm-hybrid' = @{ drv = 'mcdm'; render = $false; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm'; CHARSIU_MCDM_FAST = '1'; CHARSIU_MCDM_ALIST = 'status'; CHARSIU_MCDM_ESCAPE_TASKS = '4' } }
    'mcdm-escape' = @{ drv = 'mcdm'; render = $false; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm'; CHARSIU_MCDM_ESCAPE_TASKS = '64' } }
    'mcdm-m0'     = @{ drv = 'mcdm'; render = $false; env = @{ CHARSIU_NPU_TRANSPORT = 'mcdm-escape' } }
}
# the arm names in order, as a plain array (no dictionary key collections
# in pipelines: Windows PowerShell 5.1 handles those differently)
$names = @('kmdf', 'mcdm', 'mcdm-m3', 'mcdm-fast', 'mcdm-lean', 'mcdm-async', 'mcdm-hybrid', 'mcdm-escape', 'mcdm-m0')
$run = @()
foreach ($k in $names) {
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
    $mine = "pid_$($p.Id)_"
    while (-not $p.HasExited) {
        if ($sample -and $luid) {
            $c = Get-Counter "\GPU Engine(*$luid*)\Utilization Percentage" -ErrorAction SilentlyContinue
            $got = $false
            if ($c) {
                foreach ($s in $c.CounterSamples) {
                    # this process's instances only: the wildcard also finds
                    # earlier processes' (at 0), and before this one opened
                    # its contexts it found only those (12-17: mcdm rep 1 read
                    # 0.0% on every engine). Node N is eng_N (0..2 the cores, 3 paging)
                    if ("$($s.InstanceName)" -notlike "*$mine*") { continue }
                    $mi = [regex]::Match("$($s.InstanceName)", '_eng_(\d+)_')
                    if (-not $mi.Success) { continue }
                    $got = $true
                    $n = 'eng' + $mi.Groups[1].Value
                    if (-not $eng.ContainsKey($n)) { $eng[$n] = 0.0 }
                    if ($s.CookedValue -gt $eng[$n]) { $eng[$n] = $s.CookedValue }
                }
            }
            if (-not $got) { Start-Sleep -Milliseconds 200 }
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
    CHARSIU_NPU_QUANT = '1'
    CHARSIU_NPU = '1'; CHARSIU_NPU3588_CORES = "$Cores"; CHARSIU_RKNPU_STATS = '1'
    # the M3 arms are about D3DKMTRender (npu-bench.ps1 has the arms with these on)
    CHARSIU_MCDM_TRIO = '0'; CHARSIU_MCDM_CHAIN = '0'
}
if ($Weights -eq 'int8') { $base['CHARSIU_NPU_W4V'] = '0'; $base['CHARSIU_NPU3588_W4'] = '0' }
if ($Weights -eq 'int4') {
    $base['CHARSIU_NPU3588_W4'] = '1'; $base['CHARSIU_NPU_W4V'] = '1'
    $base['CHARSIU_NPU_W4_GROUP'] = '1024'; $base['CHARSIU_NPU_KMAX'] = '1024'
    if (Test-Path -LiteralPath "$Model.aclip") { $base['CHARSIU_NPU_W4_ACLIP'] = "$((Resolve-Path -LiteralPath "$Model.aclip").Path)" }
}
# The weights charsiu says it ran (npu-bench.ps1 has the same): int8, int4
# table, int4 plain, int4 ?, or ? when it says nothing.
function Weights-Ran([string]$t) {
    if ($t -match 'charsiu: rk3588 int8 weights \(w8a8\)') { return 'int8' }
    if ($t -notmatch 'charsiu: rk3588 int4 weights \(W4A8\)') { return '?' }
    if ($t -match 'plain int4 steps|the int4 steps stay plain') { return 'int4 plain' }
    if ($t -match "with the step table|int4 steps chosen by calibration|int4 steps from this model's own calibration") { return 'int4 table' }
    if ($t -match 'without a step table for this file') { return 'int4 plain' }
    return 'int4 ?'
}
function Weights-Wrong([string]$ran) {
    if ($Weights -eq 'int4') { return $ran -notlike 'int4*' }
    if ($Weights -eq 'int8') { return $ran -ne 'int8' }
    return $false
}
$script:Wrong = 0
function Arm-Env([string]$arm) { $e = $base.Clone(); foreach ($k in $all[$arm].env.Keys) { $e[$k] = $all[$arm].env[$k] }; return $e }

function Calls([string]$t) {
    $m = [regex]::Matches($t, 'charsiu: rk3588 NPU: (\d+) calls.* (\d+) refused to the CPU')
    if ($m.Count) { return @([int]$m[$m.Count - 1].Groups[1].Value, [int]$m[$m.Count - 1].Groups[2].Value) }
    return @(0, -1)
}

# ---- correctness, every arm
$ok = @{}
$hashOf = @{}
Say "== logits fnv64$(if ($Want) { " against $Want" } else { ', one value for every arm' }), $Cores core(s), weights asked: $Weights"
foreach ($arm in $run) {
    $o = Join-Path $Log "ppl-$arm.txt"
    $r = Run 'charsiu_ppl.exe' @($Model, $Corpus, '-n', '64') (Arm-Env $arm) $o $false
    $t = [IO.File]::ReadAllText($o)
    $h = [regex]::Matches($t, 'logits fnv64 ([0-9a-f]{16})')
    $hv = if ($h.Count) { $h[$h.Count - 1].Groups[1].Value } else { 'none' }
    $cr = Calls $t
    # case-sensitive: the stats lines say "timeouts" and "dma errors" (counts),
    # a failure says TIMED OUT, DMA ERROR, IOMMU FAULT
    $bad = $t -cmatch 'OFF after a failure|TIMED OUT|IOMMU FAULT|DMA ERROR|SUBMIT of .* failed'
    $wr = Weights-Ran $t
    $hashOf[$arm] = $hv
    $ok[$arm] = ($r.Code -eq 0 -and $hv -ne 'none' -and (-not $Want -or $hv -eq $Want) -and $cr[0] -gt 0 -and $cr[1] -eq 0 -and -not $bad -and -not (Weights-Wrong $wr))
    Say ("  {0,-16} {1} fnv64 {2}, {3} NPU calls, {4} refused{5}, weights {6}" -f $arm, $(if ($ok[$arm]) { 'PASS' } else { 'FAIL' }), $hv, $cr[0], $cr[1], $(if ($bad) { ', a job failed' } else { '' }), $wr)
    if (Weights-Wrong $wr) { Say "    asked for $Weights weights, charsiu ran $wr (ppl-$arm.txt says why)"; $script:Wrong++ }
}
# without a fixed value the arms must still agree; that value is the reference
$hvs = @($run | ForEach-Object { $hashOf[$_] } | Sort-Object -Unique)
if ($hvs.Count -ne 1) {
    Say "  FNV64 DIFFERS between the arms: $(($run | ForEach-Object { "$_ $($hashOf[$_])" }) -join ', ')"
    foreach ($arm in $run) { $ok[$arm] = $false }
}
$RefHash = if ($Want) { $Want } else { $hvs[0] }
if (-not $Want) { Say "  logits fnv64 $($hvs -join ' ') has no fixed value for these weights: compare it with the same charsiu_ppl command on Linux (ppl-$($run[0]).txt has the model and -n 64; the variables are this script's)" }

# ---- speed, interleaved
# The first Get-Counter of a session loads PDH, which takes seconds: done
# here, so the first sampled run is sampled from its start.
if ($luid) { $null = Get-Counter "\GPU Engine(*)\Utilization Percentage" -MaxSamples 1 -ErrorAction SilentlyContinue }
$rows = @()
Say "== charsiu_run, $Tokens tokens, $Reps rep(s)"
for ($i = 1; $i -le $Reps; $i++) {
    foreach ($arm in $run) {
        $o = Join-Path $Log "run-$arm-$i.txt"
        $r = Run 'charsiu_run.exe' @($Model, '-f', $prompt, '-n', "$Tokens", '--ignore-eos', '-c', '1024', '-t', '4') (Arm-Env $arm) $o ($i -eq 1 -and $all[$arm].render)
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
        # a second WAIT a job answered UNKNOWN (the 12-17 run: one stderr line a job)
        $unk = ([regex]::Matches($t, 'WAIT result 3')).Count
        $eng = ''
        if ($r.Engines.Count) {
            $inv = [Globalization.CultureInfo]::InvariantCulture
            $eng = ((@($r.Engines.Keys) | Sort-Object | ForEach-Object { $_ + '=' + ([double]$r.Engines[$_]).ToString('F1', $inv) + '%' }) -join ' ')
        }
        $row = [pscustomobject]@{
            stamp = $Stamp; driver = $driver; arm = $arm; rep = $i; rc = $r.Code; exact = $ok[$arm]
            prompt_tok = if ($mp.Success) { [int]$mp.Groups[1].Value } else { 0 }
            prompt_tok_s = if ($mp.Success) { [double]$mp.Groups[3].Value } else { 0 }
            gen_tok_s = if ($mg.Success) { [double]$mg.Groups[3].Value } else { 0 }
            calls = $cr[0]; refused = $cr[1]
            overhead_us = if ($nj) { [Math]::Round($ov / $nj, 1) } else { '' }
            md5 = $md5; engines = $eng; unknown_waits = $unk
            asked = $Weights; weights = (Weights-Ran $t); fnv64 = $hashOf[$arm]
        }
        $rows += $row
        if (Weights-Wrong $row.weights) { Say "  $arm rep ${i}: asked for $Weights weights, charsiu ran $($row.weights)"; $script:Wrong++ }
        if ($row.refused -gt 0) { Say "  $arm rep ${i}: $($row.refused) calls were refused to the CPU"; $script:Wrong++ }
        Say ("  {0,-16} rep {1}: prompt {2} tok/s, gen {3} tok/s, {4} calls{5}{6}{7}" -f $arm, $i, $row.prompt_tok_s, $row.gen_tok_s, $row.calls,
            $(if ($row.overhead_us -ne '') { ", overhead $($row.overhead_us) us a job" } else { '' }), $(if ($eng) { ", engines max $eng" } else { '' }),
            $(if ($unk) { ", $unk WAITs said UNKNOWN" } else { '' }))
    }
}
$csv = Join-Path $Out 'results.csv'
# results of an older version of this script: give them the new columns
# (no weights column means int8: nothing else was run)
if ((Test-Path $csv) -and $rows.Count) {
    $have = @((Get-Content $csv -TotalCount 1) -split ',' | ForEach-Object { $_.Trim('"') })
    if (@($rows[0].PSObject.Properties.Name | Where-Object { $have -notcontains $_ }).Count) {
        $old = @(Import-Csv $csv)
        $old | Select-Object -Property @($rows[0].PSObject.Properties.Name) | Export-Csv -NoTypeInformation -Encoding ASCII -Path $csv
    }
}
$rows | Export-Csv -NoTypeInformation -Encoding ASCII -Append -Force -Path $csv     # -Force: an older results.csv lacks unknown_waits
$rows | Format-Table -AutoSize | Out-String -Width 300 | Set-Content -Encoding ASCII (Join-Path $Out "summary-$driver.txt")

$texts = @($rows | ForEach-Object md5 | Sort-Object -Unique)
Say ("text: {0} distinct over {1} runs{2}" -f $texts.Count, $rows.Count, $(if ($texts.Count -eq 1) { ' (all agree)' } else { ' (DIFFERENT)' }))

# Three engines busy: every core engine of the NPU showed work in a Render arm.
if ($driver -eq 'mcdm') {
    if (-not $luid) { Say 'engines: no AdapterLuidLow/High in the driver trace, not sampled' }
    else {
        $seen = New-Object 'System.Collections.Generic.SortedSet[int]'
        foreach ($r in $rows) {
            if (-not $all[$r.arm].render -or -not $r.engines) { continue }
            foreach ($p in ("$($r.engines)" -split ' ')) {
                $m = [regex]::Match($p, '^eng(\d+)=([0-9.]+)%$')
                if ($m.Success -and [double]::Parse($m.Groups[2].Value, [Globalization.CultureInfo]::InvariantCulture) -gt 0 -and
                    [int]$m.Groups[1].Value -lt 3) { [void]$seen.Add([int]$m.Groups[1].Value) }
            }
        }
        $list = @($seen | ForEach-Object { "core $_" }) -join ', '
        Say ("engines: {0} core engine(s) busy ({1}){2}" -f $seen.Count, $list, $(if ($seen.Count -ge $Cores) { ' PASS' } else { ' FAIL' }))
    }
}

# The one-process rule (physical mode): dxgkrnl lets one process have a
# device on the adapter. While A holds the NPU, B (CHARSIU_NPU_WAIT=0) must
# say it is in use, and C must wait, then run exact on the NPU.
if ($driver -eq 'mcdm' -and -not $NoMulti) {
    Say '== one process at a time'
    $envA = Arm-Env 'mcdm'
    $envB = Arm-Env 'mcdm'; $envB['CHARSIU_NPU_WAIT'] = '0'
    $envC = Arm-Env 'mcdm'
    function Start-Bg([string]$exe, [string[]]$a, [hashtable]$envs, [string]$out) {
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
        return [pscustomobject]@{ P = $p; O = $p.StandardOutput.ReadToEndAsync(); E = $p.StandardError.ReadToEndAsync(); Out = $out }
    }
    function End-Bg($b) { $b.P.WaitForExit(); [IO.File]::WriteAllText($b.Out, $b.O.Result + $b.E.Result); return [IO.File]::ReadAllText($b.Out) }
    $A = Start-Bg 'charsiu_run.exe' @($Model, '-f', $prompt, '-n', '256', '--ignore-eos', '-c', '1024', '-t', '4') $envA (Join-Path $Log 'one-A.txt')
    Start-Sleep -Seconds 8
    $B = Start-Bg 'charsiu_ppl.exe' @($Model, $Corpus, '-n', '16') $envB (Join-Path $Log 'one-B.txt')
    $C = Start-Bg 'charsiu_ppl.exe' @($Model, $Corpus, '-n', '64') $envC (Join-Path $Log 'one-C.txt')
    $tA = End-Bg $A; $tB = End-Bg $B; $tC = End-Bg $C
    $aOk = $A.P.ExitCode -eq 0 -and $tA -notmatch 'in use by another process'
    $bOk = $tB -match 'the NPU is in use by another process'
    $hc = [regex]::Matches($tC, 'logits fnv64 ([0-9a-f]{16})')
    $cc = Calls $tC
    $cOk = $tC -match 'waiting for it to finish' -and $tC -match 'the NPU is free' -and $hc.Count -and
           $hc[$hc.Count - 1].Groups[1].Value -eq $RefHash -and $cc[0] -gt 0 -and $cc[1] -eq 0
    Say ("  A holds the NPU: {0}; B told it is in use: {1}; C waited, then exact on the NPU ({2} calls): {3}" -f $aOk, $bOk, $cc[0], $cOk)
    Say ("one-process rule: {0}" -f $(if ($aOk -and $bOk -and $cOk) { 'PASS' } else { 'FAIL (one-A.txt, one-B.txt, one-C.txt)' }))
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
        weights = (@($gr | ForEach-Object { $q = $_.PSObject.Properties['weights']; if ($q -and "$($q.Value)") { "$($q.Value)" } else { 'int8' } } | Sort-Object -Unique) -join '+')
        prompt = Median ($gr | ForEach-Object { [double]$_.prompt_tok_s }); gen = Median ($gr | ForEach-Object { [double]$_.gen_tok_s })
        calls = Median ($gr | ForEach-Object { [int]$_.calls }); overhead = ($gr | Select-Object -First 1).overhead_us
    }
}
Say '== medians (newest run of each arm)'
foreach ($a in $names) { if ($med[$a]) { $m = $med[$a]; Say ("  {0,-16} prompt {1,7:N2} tok/s  gen {2,6:N2} tok/s  {3} calls  exact {4}  weights {6}{5}" -f $a, $m.prompt, $m.gen, $m.calls, $m.exact, $(if ($m.overhead) { "  overhead $($m.overhead) us a job" } else { '' }), $m.weights) } }
$k = $med['kmdf']
if ($k -and $k.gen -gt 0) {
    $best = $null
    foreach ($a in $names) {
        if ($a -eq 'kmdf') { continue }
        $m = $med[$a]
        if (-not $m -or $m.gen -le 0) { continue }
        if ($m.weights -ne $k.weights) { Say ("  {0,-16} vs kmdf: not compared, the weights differ ({1} and {2})" -f $a, $m.weights, $k.weights); continue }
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
if ($script:Wrong) { Say "NOT AS ASKED: $($script:Wrong) run(s) with other weights than $Weights, or with calls refused to the CPU"; exit 1 }
exit 0
