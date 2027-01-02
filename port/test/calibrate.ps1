# calibrate.ps1 - the package, on Windows on Arm, without an NPU
#
#   calibrate.ps1 -Package DIR -Model FILE.gguf [-Table FILE.aclip] [-Prompt TEXT -Want REGEX]
#
# What a Linux machine cannot say about the port: charsiu_calibrate.exe makes
# the step table charsiu makes on Linux (Table), byte for byte; the front
# door makes one by itself for a model that has none and then answers with
# int4 weights; stopping charsiu stops the calibration; with the NPU off the
# CPU runs as the CPU; a file past 2 GiB opens. It prints times and peak
# memory, which int4_prepare.c's figures come from.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only
param([Parameter(Mandatory)][string]$Package, [Parameter(Mandatory)][string]$Model, [string]$Table = '',
      [string]$Prompt = 'The capital of France is', [string]$Want = 'the capital of', [switch]$Quick)
$ErrorActionPreference = 'Stop'
$Package = (Resolve-Path $Package).Path; $Model = (Resolve-Path $Model).Path
$T = Join-Path ([IO.Path]::GetTempPath()) "cal $PID"        # a space, as in C:\Program Files
New-Item -ItemType Directory -Force -Path "$T\models" | Out-Null
$script:bad = 0
function Check($ok, $what) { if ($ok) { "ok    $what" } else { "FAIL  $what"; $script:bad++ } }
Get-ChildItem Env:CHARSIU_* | ForEach-Object { Remove-Item "Env:$($_.Name)" }
$door = Join-Path $Package 'charsiu.ps1'
$name = [IO.Path]::GetFileName($Model)
$m = "$T\models\$name"
Copy-Item $Model $m

# the steps, without the header and its free text
function Get-Steps([string]$f) {
    $b = [IO.File]::ReadAllBytes($f)
    if ([Text.Encoding]::ASCII.GetString($b, 0, 8) -ne 'CSACLIP2') { throw "$f is not a step table" }
    $at = 12 + [BitConverter]::ToUInt32($b, 8)
    $sha = [Security.Cryptography.SHA256]::Create()
    return "$($b.Length - $at) bytes " + [BitConverter]::ToString($sha.ComputeHash($b, $at, $b.Length - $at)).Replace('-', '').Substring(0, 16)
}
# a program with its output in files: exit code, seconds
function Run([string]$exe, [string[]]$a, [string]$out) {
    $q = ($a | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process -FilePath $exe -ArgumentList $q -NoNewWindow -PassThru -RedirectStandardOutput "$out.o" -RedirectStandardError "$out.e"
    $null = $p.Handle
    $p.WaitForExit()
    return [pscustomobject]@{ Code = $p.ExitCode; Seconds = $sw.Elapsed.TotalSeconds }
}
# what it answered, without the [statistics]
function Answer([string]$out) { return ((Get-Content "$out.o" | Where-Object { $_ -notmatch '^\[' }) -join "`n").Trim() }
$ps = (Get-Command powershell).Source
function Door([string[]]$a, [string]$out) { return Run $ps (@('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $door) + $a) $out }

"== charsiu_calibrate.exe on $name"
$env:CALIBRATE_PEAK = "$T\peak.txt"
$r = Run "$Package\charsiu_calibrate.exe" @($m, '-o', "$T\self.aclip") "$T\cal"
Get-Content "$T\cal.e" | Select-Object -Last 8
Check ($r.Code -eq 0 -and (Test-Path "$T\self.aclip")) "a table in $([int]$r.Seconds) s"
Get-Content "$T\peak.txt" -ErrorAction SilentlyContinue
if ($r.Code -eq 0 -and $Table) {
    $x = Get-Steps "$T\self.aclip"; $y = Get-Steps $Table
    Check ($x -eq $y) "the steps are the ones made on Linux ($x; Linux $y)"
}
Check (-not (Get-ChildItem "$T\self.aclip.tmp*")) 'no working folder is left'

"== the front door, a model with no table, as on an RK3576, and a table asked for"
$env:CHARSIU_HOME = "$T\home"; $env:CHARSIU_SOC = 'rk3576'; $env:CHARSIU_NPU = '1'; $env:CHARSIU_NO_NPU_HINT = '1'
$env:CHARSIU_ACLIP_URL = 'http://127.0.0.1:1'      # no published one
$env:CHARSIU_ACLIP_SELFCAL = '1'                     # [npu] aclip_selfcal = always
$r = Door @('run', $m, '-p', $Prompt, '-n', '24') "$T\first"
Get-Content "$T\first.e", "$T\first.o" | Where-Object { $_ -match 'step table|calibrat|int4|int8|CPUs |tok/s' }
"answer: $(Answer "$T\first")"
$e = Get-Content -Raw "$T\first.e"
Check ($e -match 'making one now, once') 'it says that it makes a table'
Check ($e -match 'reading calibration text: \d+/\d+ tokens') 'the progress reaches the caller'
Check (@(Get-ChildItem "$T\home\aclip\$name.*.aclip").Count -eq 1) 'the table is kept for this user'
Check ((Get-Content -Raw "$T\first.o") -match $Want) "int4 weights with the table answer /$Want/"
if ($Table) {
    # in the place of this user's own (naming it in CHARSIU_NPU_W4_ACLIP
    # would leave out the eight-bit k and v that go with one)
    $own = (Get-ChildItem "$T\home\aclip\$name.*.aclip").FullName
    Move-Item $own "$T\own.aclip"; Copy-Item $Table $own
    $r = Door @('run', $m, '-p', $Prompt, '-n', '24') "$T\linux"
    Move-Item "$T\own.aclip" $own -Force
    $x = Answer "$T\first"
    Check ($x -and $x -eq (Answer "$T\linux")) 'and word for word what the table made on Linux gives'
}
$r = Door @('run', $m, '-p', $Prompt, '-n', '8') "$T\second"
Check ((Get-Content -Raw "$T\second.e") -notmatch 'making one now') 'the second run finds it'

"== stopping charsiu stops the calibration"
Remove-Item "$T\home\aclip\*" -Recurse -Force
$q = '"' + $m + '" -p hi -n 4'
$env:CHARSIU_ACLIP_DIR = "$T\home\aclip"; $env:CHARSIU_NPU_QUANT = '1'; $env:CHARSIU_NPU_W4V = '1'
$p = Start-Process "$Package\charsiu_run.exe" -ArgumentList $q -PassThru -NoNewWindow -RedirectStandardError "$T\k.e" -RedirectStandardOutput "$T\k.o"
for ($i = 0; $i -lt 60 -and @(Get-Process charsiu_calibrate -ErrorAction SilentlyContinue).Count -lt 2; $i++) { Start-Sleep -Milliseconds 250 }
$n = @(Get-Process charsiu_calibrate -ErrorAction SilentlyContinue).Count
Stop-Process -Id $p.Id -Force; Start-Sleep 2
Check ($n -eq 2 -and -not (Get-Process charsiu_calibrate -ErrorAction SilentlyContinue)) "the calibrator and its pass ran ($n) and are gone"
Remove-Item Env:CHARSIU_ACLIP_DIR, Env:CHARSIU_NPU_QUANT, Env:CHARSIU_NPU_W4V

"== the CPU, threads and speed"
$env:CHARSIU_NPU = '0'
$r = Door @('run', $m, '--show') "$T\show"
Check ((Get-Content -Raw "$T\show.o") -notmatch 'CHARSIU_NPU_(QUANT|W4V)') 'NPU off: none of its settings'
$r = Door @('run', $m, '-p', $Prompt, '-n', '48') "$T\cpu"
Get-Content "$T\cpu.e", "$T\cpu.o" | Where-Object { $_ -match 'CPUs |thread|tok/s|repack' }
Check ((Get-Content -Raw "$T\cpu.o") -match $Want) 'the CPU answers'
# the picture half is looked for in the model's folder, also behind a \
$w = $m.Replace('/', '\'); $half = Join-Path (Split-Path $w) "mmproj-$(Split-Path $w -Leaf)"
if (-not (Test-Path $half)) {
    [IO.File]::WriteAllText($half, 'not a model')
    $r = Run "$Package\charsiu_run.exe" @($w, '--image', 'none.jpg', '-p', 'hi', '-n', '1') "$T\half"
    Remove-Item $half
    Check ($r.Code -ne 0 -and (Get-Content -Raw "$T\half.e") -notmatch 'does not see pictures') 'a picture model finds its other half'
}
$env:CHARSIU_NPU_QUANT = '1'; $env:CHARSIU_NPU_W4V = '1'
$r = Run "$Package\charsiu_run.exe" @($m, '-t', '4', '-p', $Prompt, '-n', '16') "$T\imitate"
'imitating the NPU instead (what NPU off gave before):'
Get-Content "$T\imitate.o" | Where-Object { $_ -match 'tok/s' }
Remove-Item Env:CHARSIU_NPU_QUANT, Env:CHARSIU_NPU_W4V

if (-not $Quick) {
    "== a model past 2 GiB"
    Copy-Item $Model "$T\big.gguf"
    & fsutil sparse setflag "$T\big.gguf" | Out-Null
    $f = [IO.File]::OpenWrite("$T\big.gguf"); $f.SetLength(2300MB); $f.Close()
    $r = Run "$Package\charsiu_check.exe" @("$T\big.gguf") "$T\big"
    Check ($r.Code -eq 0) "charsiu_check opens it ($((Get-Content "$T\big.o", "$T\big.e") | Select-Object -Last 1))"
}
Remove-Item -Recurse -Force $T -ErrorAction SilentlyContinue
if ($script:bad) { "$script:bad checks failed"; exit 1 }
'calibrate.ps1: all passed'
