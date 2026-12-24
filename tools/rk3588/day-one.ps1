# day-one.ps1 - charsiu's RK3588 first-day checks, steps 1 to 3, under Windows
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File day-one.ps1 -Model R:\npu\Qwen3-0.6B-Q4_0.gguf
#
# The same commands, inputs and gates as charsiu's tools/rk3588_day_one.sh
# (external/charsiu), with charsiu's own programs built for Windows
# (rk3588_gemm_test.exe, charsiu_ppl.exe from the charsiu-m7-arm64 artifact)
# running through rknpu.sys. Step 0 is `rknputest info` (docs/dev/rk3588.md).
# Stops at the first failure; every output goes to a log folder beside it.
#
#   1  rk3588_gemm_test: Mesa's int8 program, the control must PASS
#   2  rk3588_gemm_test --i32 64 32, --i32 1024 256: every w = 1 row PASS;
#      --i32 --tiled 2048 2048: every row PASS
#   3  charsiu_ppl, Qwen3-0.6B-Q4_0 (md5 45f23a28...), long.txt, -n 64: the
#      logits fnv64 is 9363d6e93c06e3ac on the CPU and on the NPU (one core,
#      token loop and --batch), the NPU arms with calls > 0 and 0 refused.
#      -Cores 2 or 3 repeats the NPU arms on that many cores (charsiu's
#      step 4, by hand on Linux).
#
# 9363d6e93c06e3ac is the CPU reference the board gives on Linux and on
# Windows alike (charsiu's rk3588_day_one.sh still says f0073e7c9771faf8, its
# desk simulator's). Runs under Windows PowerShell 5.1 and PowerShell 7: the
# programs' output goes to the logs through .NET, not PowerShell's
# redirection, which in 5.1 wraps stderr lines at the console width (100
# columns) and broke the patterns below; and the script's folder is found
# after param(), where 5.1 can leave $PSScriptRoot empty.
#
# -Weights picks step 3's weights. int8 is the default and the only mode
# 9363d6e93c06e3ac belongs to. int4 (W4A8): the CPU arm is charsiu's CPU
# reference of the same arithmetic (CHARSIU_NPU=0 with CHARSIU_NPU_W4V=1,
# group and K slice 1024, and MODEL.gguf.aclip when it is beside the model),
# the NPU arms add CHARSIU_NPU3588_W4=1, and all three must give one hash,
# which is printed. auto sets neither variable for the NPU arms, so charsiu's
# own rule decides; that rule runs only with the NPU on, so there is no CPU
# arm and the two NPU arms must agree. -Want HASH asks for a value. Each NPU
# line says which weights charsiu ran; int4 asked and int8 run is a failure.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only

param(
    [Parameter(Mandatory = $true)][string]$Model,
    [string]$Corpus = '',
    [int]$Cores = 1,
    [string]$Bin = '',
    [ValidateSet('int8', 'int4', 'auto')][string]$Weights = 'int8',
    [string]$Want = ''
)

$ErrorActionPreference = 'Continue'
$Here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
if (-not $Bin) { $Bin = $Here }
if (-not $Corpus) { $Corpus = Join-Path $Here 'long.txt' }
# the CPU reference in int8, the same on the board under Linux and Windows
if (-not $Want -and $Weights -eq 'int8') { $Want = '9363d6e93c06e3ac' }
$Want = $Want.ToLower()
$ModelMd5 = '45f23a28'
$Log = Join-Path $Here ('log-rk3588-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force -Path $Log | Out-Null

function Say([string]$t) { $t | Tee-Object -FilePath (Join-Path $Log 'summary.txt') -Append }
function Stop-At([string]$step, [string]$why) { Say "STOP at ${step}: $why"; Say "logs: $Log"; exit 1 }

# Nothing from the environment reaches an arm but what it names (as the .sh)
Get-ChildItem Env: | Where-Object { $_.Name -like 'CHARSIU_*' -and $_.Name -ne 'CHARSIU_SOC' } | ForEach-Object {
    Say "note: unsetting $($_.Name) from the environment"
    Remove-Item "Env:$($_.Name)"
}
$env:CHARSIU_KV16 = '0'; $env:CHARSIU_ATTN_PV_FMA = '0'; $env:CHARSIU_NPU3588_LATTN = '0'

# One argument as the C runtime splits a command line back into argv.
function Quote-Arg([string]$s) {
    if ($s -ne '' -and $s -notmatch '[\s"]') { return $s }
    $r = '"'
    $bs = 0
    foreach ($ch in $s.ToCharArray()) {
        if ($ch -eq [char]'\') { $bs++; continue }
        if ($ch -eq [char]'"') { $r += ('\' * ($bs * 2 + 1)) + '"'; $bs = 0; continue }
        $r += ('\' * $bs) + $ch
        $bs = 0
    }
    return $r + ('\' * ($bs * 2)) + '"'
}

# The program's stdout, then its stderr, into $out, line for line (no
# console-width wrapping, no "NativeCommandError" decoration); its exit code.
function Run([string]$exe, [string[]]$a, [string]$out) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $Bin $exe
    $psi.Arguments = (@($a) | ForEach-Object { Quote-Arg $_ }) -join ' '
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = (Get-Location).Path
    $p = [System.Diagnostics.Process]::Start($psi)
    $err = $p.StandardError.ReadToEndAsync()
    $o = $p.StandardOutput.ReadToEnd()
    $p.WaitForExit()
    [System.IO.File]::WriteAllText($out, $o + $err.Result)
    return $p.ExitCode
}

if (-not (Test-Path $Model)) { Stop-At 0 "no model at $Model" }
$m = (Get-FileHash -Algorithm MD5 $Model).Hash.ToLower().Substring(0, 8)
# only the int8 reference is tied to one file; any other hash is this run's own
if ($Want -eq '9363d6e93c06e3ac' -and $m -ne $ModelMd5) { Stop-At 0 "model md5 $m, not ${ModelMd5}: the reference hash belongs to another file" }
Say "model: $(Split-Path -Leaf $Model), md5 $m"
if (-not (Test-Path $Corpus)) { Stop-At 0 "no corpus at $Corpus" }

Say '== 1. rk3588_gemm_test (Mesa''s int8 program)'
$out = Join-Path $Log '1-gemm.txt'
$rc = Run 'rk3588_gemm_test.exe' @() $out
if ($rc -eq 1) { Stop-At 1 'rk3588_gemm_test could not open the RK3588 NPU (1-gemm.txt)' }
if ($rc -eq 2) { Stop-At 1 'THE CONTROL DID NOT PASS: the emitter, the driver or the clock is wrong' }
if ($rc -ne 0) { Stop-At 1 "rk3588_gemm_test exited $rc (crash?)" }
$ctl = (Select-String -Path $out -Pattern '^  control ' | Select-Object -First 1).Line
if ($ctl -notmatch 'PASS') { Stop-At 1 "no PASS on the control line: $ctl" }
Say "  control: $ctl"

Say '== 2. rk3588_gemm_test --i32 (rocket-userspace''s program)'
$i = 0
foreach ($args2 in @(@('--i32', '64', '32'), @('--i32', '1024', '256'))) {
    $i++
    $out = Join-Path $Log "2$i-i32.txt"
    $rc = Run 'rk3588_gemm_test.exe' $args2 $out
    if ($rc -eq 2) { Stop-At 2 "rk3588_gemm_test $args2 : the i32 control did not pass ($out); retry with --no-slack" }
    if ($rc -ne 0) { Stop-At 2 "rk3588_gemm_test $args2 exited $rc ($out)" }
    $rows = @(Select-String -Path $out -Pattern '^  (control|height) ')
    $bad = @($rows | Where-Object { $_.Line -notmatch 'PASS *$' })
    if ($rows.Count -lt 8) { Stop-At 2 "rk3588_gemm_test $args2 printed $($rows.Count) w = 1 rows, expected 8 ($out)" }
    if ($bad.Count -ne 0) { Stop-At 2 "rk3588_gemm_test $args2 : $($bad.Count) of $($rows.Count) w = 1 rows not a clean PASS ($out)" }
    Say "  $args2 : $($rows.Count) of $($rows.Count) w = 1 rows PASS"
}
$out = Join-Path $Log '23-i32-tiled.txt'
$rc = Run 'rk3588_gemm_test.exe' @('--i32', '--tiled', '2048', '2048') $out
if ($rc -ne 0) { Stop-At 2 "rk3588_gemm_test --i32 --tiled 2048 2048 exited $rc ($out)" }
$line = (Select-String -Path $out -Pattern '^[0-9]+ of [0-9]+ pass$' | Select-Object -Last 1).Line
if (-not $line -or $line -notmatch '^(\d+) of (\d+) pass$' -or $Matches[1] -ne $Matches[2] -or [int]$Matches[2] -eq 0) {
    Stop-At 2 "--i32 --tiled 2048 2048: '$line' ($out)"
}
if (Select-String -Path $out -Pattern 'VOID' -Quiet) { Stop-At 2 "--i32 --tiled 2048 2048: a VOID row ($out)" }
Say "  --i32 --tiled 2048 2048: $line"

Say "== 3. charsiu_ppl, $(if ($Weights -eq 'auto') { 'NPU' } else { 'CPU and NPU' }) on $Cores core(s), weights asked: $Weights, logits fnv64 $(if ($Want) { "against $Want" } else { 'one value for every arm' })"
# the weights charsiu says it ran (npu-bench.ps1 has the same)
function Weights-Ran([string]$t) {
    if ($t -match 'charsiu: rk3588 int8 weights \(w8a8\)') { return 'int8' }
    if ($t -notmatch 'charsiu: rk3588 int4 weights \(W4A8\)') { return '?' }
    if ($t -match 'plain int4 steps|the int4 steps stay plain') { return 'int4 plain' }
    if ($t -match "with the step table|int4 steps chosen by calibration|int4 steps from this model's own calibration") { return 'int4 table' }
    if ($t -match 'without a step table for this file') { return 'int4 plain' }
    return 'int4 ?'
}
$script:Ref = $Want     # without a fixed value, the first arm's hash
function Arm([string]$tag, [string]$npu, [string[]]$extra) {
    $out = Join-Path $Log "3-$tag.txt"
    foreach ($v in 'CHARSIU_NPU_W4V', 'CHARSIU_NPU3588_W4', 'CHARSIU_NPU_W4_GROUP', 'CHARSIU_NPU_KMAX', 'CHARSIU_NPU_W4_ACLIP') {
        Remove-Item "Env:$v" -ErrorAction SilentlyContinue
    }
    $env:CHARSIU_NPU_QUANT = '1'
    if ($Weights -eq 'int8') { $env:CHARSIU_NPU_W4V = '0'; $env:CHARSIU_NPU3588_W4 = '0' }
    if ($Weights -eq 'int4') {
        $env:CHARSIU_NPU_W4V = '1'; $env:CHARSIU_NPU_W4_GROUP = '1024'; $env:CHARSIU_NPU_KMAX = '1024'
        if ($npu -ne '0') { $env:CHARSIU_NPU3588_W4 = '1' }
        if (Test-Path -LiteralPath "$Model.aclip") { $env:CHARSIU_NPU_W4_ACLIP = "$Model.aclip" }
    }
    $env:CHARSIU_NPU = $npu; $env:CHARSIU_NPU3588_CORES = "$Cores"
    $rc = Run 'charsiu_ppl.exe' (@($Model, $Corpus, '-n', '64') + $extra) $out
    if ($rc -ne 0) { Stop-At 3 "$tag exited $rc ($out)" }
    $h = (Select-String -Path $out -Pattern 'logits fnv64 ([0-9a-f]{16})' | Select-Object -Last 1)
    if (-not $h) { Stop-At 3 "$tag printed no logits fnv64 ($out)" }
    $hv = $h.Matches[0].Groups[1].Value
    # the weights first: other weights give another hash, and this says why
    if ($npu -ne '0') {
        $script:Ran = Weights-Ran ([IO.File]::ReadAllText($out))
        if ($Weights -eq 'int4' -and $script:Ran -notlike 'int4*') { Stop-At 3 "${tag}: asked for int4 weights, charsiu ran $($script:Ran) ($out says why)" }
        if ($Weights -eq 'int8' -and $script:Ran -ne 'int8') { Stop-At 3 "${tag}: asked for int8 weights, charsiu ran $($script:Ran) ($out)" }
    }
    if (-not $script:Ref) { $script:Ref = $hv }
    if ($hv -ne $script:Ref) { Stop-At 3 "$tag logits fnv64 $hv, want $($script:Ref) ($out)" }
    return $out
}
function Npu-Counts([string]$tag, [string]$out) {
    if (Select-String -Path $out -Pattern 'rk3588 NPU not used|could not be opened|NPU job of .* failed|stays on the CPU on the rk3588' -Quiet) {
        Stop-At 3 "${tag}: the NPU did not run every call ($out)"
    }
    $r = (Select-String -Path $out -Pattern 'charsiu: rk3588 NPU: ' | Select-Object -Last 1).Line
    if (-not $r) { Stop-At 3 "${tag}: no rk3588 NPU report, the backend never opened ($out)" }
    if ($r -match 'OFF after a failure') { Stop-At 3 "${tag}: the backend turned itself OFF after a failure ($out)" }
    if ($r -notmatch 'NPU: (\d+) calls') { Stop-At 3 "${tag}: no call count ($out)" }
    $calls = [int]$Matches[1]
    if ($r -notmatch ' (\d+) refused to the CPU') { Stop-At 3 "${tag}: no refusal count ($out)" }
    $refused = [int]$Matches[1]
    if ($calls -le 0) { Stop-At 3 "${tag}: 0 NPU calls ($out)" }
    if ($refused -ne 0) { Stop-At 3 "${tag}: $refused calls refused to the CPU ($out)" }
    Say "  ${tag}: fnv64 $($script:Ref), $calls NPU calls, 0 refused, weights $($script:Ran)"
}
if ($Weights -ne 'auto') {
    $null = Arm 'cpu' '0' @()
    Say "  cpu: fnv64 $($script:Ref)$(if ($Weights -eq 'int4') { ' (the CPU reference of the int4 arithmetic)' })"
}
$o = Arm 'npu' '1' @()
Npu-Counts 'npu' $o
$o = Arm 'npu-batch' '1' @('--batch')
Npu-Counts 'npu-batch' $o

if (-not $Want) { Say "  logits fnv64 $($script:Ref) has no fixed value for these weights: compare it with the same charsiu_ppl command on Linux" }
Say "== steps 1 to 3 PASS on $Cores core(s), weights $($script:Ran). Next: -Cores 3, then speed"
Say "logs: $Log"
exit 0
