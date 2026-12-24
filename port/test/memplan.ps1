# memplan.ps1 - charsiu's memory plan on Windows
#
#   memplan.ps1 -Package DIR -Model FILE.gguf [-Table FILE.aclip] [-At 1536,2048,6144] [-Answers]
#
# charsiu gives its own copy of the NPU's weights back, and decides how many
# layers go to the NPU, only where it can read how much memory is free
# (/proc/meminfo, which compat_win.c answers here). Without that it kept both
# copies, and a 1.5B model used up a 4 GB board. Every way int4_prepare.c can
# leave a model has to come to a plan. On a machine without an NPU: the plan is
# made before the NPU is opened, and the CPU then imitates it.
#
# With -At it prints what is chosen with that much memory (in MB), and with
# -Answers what the model then says.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only
param([Parameter(Mandatory)][string]$Package, [Parameter(Mandatory)][string]$Model, [string]$Table = '',
      [int[]]$At = @(), [switch]$Answers)
$ErrorActionPreference = 'Stop'
$exe = Join-Path (Resolve-Path $Package).Path 'charsiu_run.exe'
$T = Join-Path ([IO.Path]::GetTempPath()) "plan $PID"
New-Item -ItemType Directory -Force -Path $T | Out-Null
$m = Join-Path $T ([IO.Path]::GetFileName($Model)); Copy-Item $Model $m
$bad = 0
Get-ChildItem Env:CHARSIU_* | ForEach-Object { Remove-Item "Env:$($_.Name)" }
$V = '0-999:attn_k+attn_v'
$int4 = @{ CHARSIU_SOC = 'rk3576'; CHARSIU_NPU = '1'; CHARSIU_NPU_QUANT = '1'; CHARSIU_NPU_W4V = '1'; CHARSIU_NPU_KMAX = '1024'
           CHARSIU_NPU_W4_GROUP = '1024'; CHARSIU_NPU_MAXN = '262144'; CHARSIU_COEF_ELEMS = '65536'
           CHARSIU_ACLIP_DIR = "$T\none"; CHARSIU_ACLIP_SELFCAL = '0'; CHARSIU_NO_WCACHE = '1'; CHARSIU_MEM_VERBOSE = '1' }
function With($more) { $e = $int4.Clone(); foreach ($k in $more.Keys) { $e[$k] = $more[$k] }; return $e }
function Run($e, [string]$a) {
    foreach ($k in $e.Keys) { Set-Item "Env:$k" $e[$k] }
    $p = Start-Process $exe -ArgumentList ('"' + $m + '" ' + $a) -PassThru -NoNewWindow -RedirectStandardOutput "$T\o" -RedirectStandardError "$T\e"
    $null = $p.Handle; $p.WaitForExit()
    foreach ($k in $e.Keys) { Remove-Item "Env:$k" }
    $err = [IO.File]::ReadAllText("$T\e")
    $r = [pscustomobject]@{ Code = $p.ExitCode; Err = $err; Out = [IO.File]::ReadAllText("$T\o", [Text.Encoding]::UTF8); Mode = ''; Avail = 0; Need = 0; Staged = '' }
    if ($err -match 'memory plan (\w+):.*avail (\d+) MB, margin \d+ MB; need (\d+) MB.*?; (\d+ of \d+) units') {
        $r.Mode = $Matches[1]; $r.Avail = [int]$Matches[2]; $r.Need = [int]$Matches[3]; $r.Staged = $Matches[4]
    }
    return $r
}

$ways = [ordered]@{
    'no table, so int8'      = With @{}
    'plain int4, asked for'  = With @{ CHARSIU_NPU_W4_ACLIP = '0' }
    'the int4 candidate'     = With @{ CHARSIU_NPU_W4_ACLIP = '0'; CHARSIU_NPU_W4_GROUP_FIT = '1'; CHARSIU_NPU_INT8_LAYERS = "$V+ffn_down" }
    'int8, asked for'        = With @{ CHARSIU_NPU_W4V = '0' }
    'an RK3588, int8'        = With @{ CHARSIU_SOC = 'rk3588'; CHARSIU_NPU_W4V = '0'; CHARSIU_NPU3588_W4 = '0' }
}
if ($Table) { $ways['the step table'] = With @{} }
"== $([IO.Path]::GetFileName($Model)): a plan on every way, from the memory that is free"
foreach ($w in $ways.Keys) {
    if ($w -eq 'the step table') { Copy-Item $Table "$m.aclip" }
    $free = [int]((Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1024)
    $r = Run $ways[$w] '-c 2048 -n 1 -p hi'
    $ok = $r.Mode -and $r.Avail -gt $free * 0.7 -and $r.Avail -lt $free * 1.3
    if (-not $ok) { $bad++; "FAIL  ${w}: plan '$($r.Mode)', avail $($r.Avail) MB, Windows says $free MB (exit $($r.Code))"; ($r.Err -split "`n")[0..14] }
    else { "ok    ${w}: $($r.Mode), avail $($r.Avail) MB of $free, $($r.Staged) units" }
}

$zh = -join [char[]](0x4EC0, 0x4E48, 0x662F, 0x20, 0x4E, 0x50, 0x55, 0xFF1F)      # what is an NPU, in Chinese
foreach ($w in @($ways.Keys | Where-Object { $_ -match 'table$|candidate|so int8' })) {
    if ($w -ne 'the step table') { Remove-Item "$m.aclip" -ErrorAction SilentlyContinue }
    elseif (-not (Test-Path "$m.aclip")) { Copy-Item $Table "$m.aclip" }
    $first = @{}
    foreach ($mb in ($At | Sort-Object -Descending)) {
        foreach ($c in '-c 2048', '') {
            $e = $ways[$w].Clone(); $e.CHARSIU_MEM_AVAIL_MB = "$mb"
            $r = Run $e "$c -n 1 -p hi"
            $ctx = if ($r.Err -match 'context (\d+) instead of (\d+)') { "context $($Matches[1]) instead of $($Matches[2])" } else { 'context kept' }
            "`n== $w, $mb MB free, $(if ($c) { $c } else { 'no -c' }): plan '$($r.Mode)', need $($r.Need) MB, $($r.Staged) units on the NPU, $ctx"
            $r.Err -split "`n" | Where-Object { $_ -match 'charsiu: (memory|no int4|k and v)|This model|this board' } | ForEach-Object { "   $($_.Trim())" }
            if ($c -and $Answers) {
                foreach ($q in 'What is the capital of France, and what is 17 + 25?', $zh) {
                    $r = Run $e "$c --chat -q --temp 0 --spec 0 -n 60 -p `"$q`""
                    $text = (($r.Out -split "`n" | Where-Object { $_ -notmatch '^\[' }) -join ' ').Trim()
                    if (-not $first.ContainsKey($q)) { $first[$q] = $text; $same = 'the reference' } elseif ($first[$q] -ceq $text) { $same = 'the same text' } else { $same = 'ANOTHER TEXT' }
                    "   [$same] $text"
                }
            }
        }
    }
}
Remove-Item -Recurse -Force $T -ErrorAction SilentlyContinue
if ($bad) { "$bad ways without a plan"; exit 1 }
'memplan.ps1: all passed'
