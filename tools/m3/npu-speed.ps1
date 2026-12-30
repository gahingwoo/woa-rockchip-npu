# npu-speed.ps1 - what would make a language model faster on the RK3588 NPU
# under Windows: one thing changed a run, every text compared.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\speed\npu-speed.ps1 -Part user
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\speed\npu-speed.ps1 -Part memory
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\speed\npu-speed.ps1 -Part round
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\speed\npu-speed.ps1 -Part decode
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\speed\npu-speed.ps1 -Part big -Model C:\npu\BIGGER.gguf
#
# Administrator, Task Manager and charsiu closed, a fan on the SoC.
#
#   user    the plain command, `charsiu run MODEL "Name three colors."`: the
#           installed charsiu (-Front), the same with three cores, and the one
#           in C:\speed\charsiu (the package charsiu-windows-arm64). Nothing is
#           set by hand, and the new one has to fetch the step table itself.
#           The first run writes the weight cache, the second reads it: one text.
#   memory  the CPU's read rate, and one NPU job at 1 GHz and at 750 MHz. The
#           job's time follows the clock: the NPU is clock bound. It does not:
#           something in front of the memory holds it. Restarts the NPU device
#           four times and puts NpuClock back as it was (needs the MCDM driver's stage line;
#           on rknpu.sys only the whole round is printed).
#   round   does Windows take three jobs in one D3DKMTRender (CHARSIU_MCDM_ROUND)
#   decode  tokens a second, the arms below, interleaved
#   big     the CPU's share on another model
#
# An arm counts as faster when its median is 5 % over base's, the ranges do not
# overlap, and its text and logits are base's to the last bit. An arm whose
# text differs fails, whatever its speed. The arm cpu-gguf computes the answer
# from the file's own weights, so it has a text of its own and is only checked
# against itself.
#
# Windows PowerShell 5.1 and PowerShell 7.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only

param(
    [Parameter(Mandatory = $true)][ValidateSet('user', 'memory', 'round', 'decode', 'big')][string]$Part,
    [string]$Model = 'C:\npu\Qwen3-0.6B-Q8_0.gguf',
    [string]$Q4File = 'C:\npu\Qwen3-0.6B-Q4_0.gguf',
    [string]$OldBin = 'C:\mcdm',
    [string]$Front = 'C:\Program Files\Rockchip Tools\npu\charsiu.ps1',
    [string]$NewFront = 'C:\speed\charsiu\charsiu.ps1',
    [string]$Shell = 'powershell.exe',
    [string]$Out = 'C:\speed\out',
    [int]$Reps = 3,
    [int]$Tokens = 128,
    [double]$StartBelow = 60,
    [double]$StopAt = 80,
    [string[]]$Arms = @(),
    # a test of this script without a board: no device, no clock, no restart
    [switch]$Fake
)

$ErrorActionPreference = 'Continue'
$Inv = [Globalization.CultureInfo]::InvariantCulture
$Here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
$Dev = 'ACPI\RKCP3588\0'
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$Dir = Join-Path $Out "$Part-$(Get-Date -Format 'yyyyMMdd-HHmmss')"
New-Item -ItemType Directory -Force -Path $Dir | Out-Null
$script:Bad = 0

function Say([string]$t) { Write-Host $t; Add-Content -Path (Join-Path $Dir 'summary.txt') -Value $t }
function Stop-Here([string]$t) { Say "STOP: $t"; exit 1 }
function F([double]$v, [string]$f) { return $v.ToString($f, $Inv) }
function Last([string]$t, [string]$re) {
    $m = [regex]::Matches($t, $re)
    if (-not $m.Count) { return 0.0 }
    return [double]::Parse($m[$m.Count - 1].Groups[1].Value, $Inv)
}
function LineOf([string]$t, [string]$re) {
    $m = [regex]::Matches($t, $re)
    if (-not $m.Count) { return '' }
    return $m[$m.Count - 1].Value.Trim()
}
function Quote-Arg([string]$s) {
    if ($s -ne '' -and $s -notmatch '[\s"]') { return $s }
    return '"' + ($s -replace '(\\*)"', '$1$1\"' -replace '(\\+)$', '$1$1') + '"'
}
# One program, with only the CHARSIU_ variables given here. Affinity 0: Windows' choice.
function Run([string]$bin, [string]$exe, [string[]]$a, [hashtable]$envs, [string]$name, [int64]$affinity = 0) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $(if ($bin) { Join-Path $bin $exe } else { $exe })
    $psi.Arguments = (@($a) | ForEach-Object { Quote-Arg $_ }) -join ' '
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $Dir
    foreach ($k in @($psi.EnvironmentVariables.Keys)) { if ($k -like 'CHARSIU_*') { $psi.EnvironmentVariables.Remove($k) } }
    foreach ($k in $envs.Keys) { $psi.EnvironmentVariables[$k] = $envs[$k] }
    $p = [System.Diagnostics.Process]::Start($psi)
    if ($affinity) { try { $p.ProcessorAffinity = [IntPtr]$affinity } catch { Say "    affinity not set: $($_.Exception.Message)" } }
    $so = $p.StandardOutput.ReadToEndAsync()
    $se = $p.StandardError.ReadToEndAsync()
    $code = -1
    if ($p.WaitForExit(300000)) { $p.WaitForExit(); $code = $p.ExitCode } else { try { $p.Kill() } catch {} }
    [IO.File]::WriteAllText((Join-Path $Dir "o-$name.txt"), $so.Result)
    [IO.File]::WriteAllText((Join-Path $Dir "e-$name.txt"), $se.Result)
    return [pscustomobject]@{ Code = $code; Text = $so.Result + "`n" + $se.Result; Stdout = $so.Result }
}

$Drv = 'mcdm'
if (-not $Fake) {
    $svc = "$((Get-PnpDeviceProperty -InstanceId $Dev -KeyName 'DEVPKEY_Device_Service' -ErrorAction SilentlyContinue).Data)"
    $ver = "$((Get-PnpDeviceProperty -InstanceId $Dev -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction SilentlyContinue).Data)"
    $Drv = switch ($svc) { 'rknpu' { 'kmdf' } 'rknpumcdm' { 'mcdm' } default { '' } }
    if (-not $Drv) { Stop-Here "no NPU driver on $Dev (service '$svc')" }
    Say "driver $svc $ver; Windows $([Environment]::OSVersion.Version); firmware $((Get-CimInstance Win32_BIOS -ErrorAction SilentlyContinue).SMBIOSBIOSVersion)"
}

# The NPU's temperature from the driver (MCDM), or 0: not known.
function Temp {
    if ($Drv -ne 'mcdm' -or -not (Test-Path (Join-Path $Here 'npumcdmtest.exe'))) { return 0.0 }
    $r = Run $Here 'npumcdmtest.exe' @('stats') @{} 'temp'
    return Last $r.Text 'TSADC channel 6: [^\r\n]*= ([0-9.]+) C'
}
function Cool {
    $t = Temp
    if ($t -ge $StopAt) { Stop-Here "the NPU is at $(F $t '0.0') C" }
    for ($i = 0; $i -lt 60 -and $t -gt $StartBelow; $i++) { Start-Sleep -Seconds 5; $t = Temp }
    return $t
}
# The slowest big core in MHz, measured as npu-bench.ps1 does it: its own source.
$script:Clock = $false
if (-not $Fake) {
    try {
        $src = [IO.File]::ReadAllText((Join-Path $Here 'npu-bench.ps1'))
        $m = [regex]::Match($src, "(?s)\`$ClockSrc = @'\r?\n(.*?)\r?\n'@")
        if (-not ('NpuBenchClock' -as [type])) { Add-Type -TypeDefinition ($m.Groups[1].Value.Replace('CHAIN', 'x^=a;x+=b;' * 64)) }
        $script:Clock = $true
    } catch { Say "the CPU clock is not measured: $($_.Exception.Message)" }
}
function Cpu-Mhz {
    if (-not $script:Clock) { return 0 }
    return (@([NpuBenchClock]::Big()) | ForEach-Object { [NpuBenchClock]::Mhz($_, 120) } | Measure-Object -Minimum).Minimum
}
function Median([double[]]$v) { $s = @($v | Sort-Object); return $s[[int][Math]::Floor(($s.Count - 1) / 2)] }

# ---- Device Parameters belong to SYSTEM
function Set-Param([string]$name, $value) {
    if ($Fake) { return $true }
    $k = "HKLM:\SYSTEM\CurrentControlSet\Enum\$Dev\Device Parameters"
    $f = Join-Path $Dir 'set.ps1'
    $line = if ($null -eq $value) { "Remove-ItemProperty -Path '$k' -Name $name -ErrorAction SilentlyContinue" }
            else { "New-ItemProperty -Path '$k' -Name $name -Value $value -PropertyType DWord -Force" }
    Set-Content -Path $f -Value $line -Encoding ascii
    schtasks /create /tn npuspeed /sc once /st 23:59 /ru SYSTEM /f /tr "powershell -NoProfile -ExecutionPolicy Bypass -File $f" | Out-Null
    schtasks /run /tn npuspeed | Out-Null
    Start-Sleep 5
    schtasks /delete /tn npuspeed /f | Out-Null
    return "$((Get-ItemProperty -Path $k -ErrorAction SilentlyContinue).$name)" -eq "$value"
}
function Restart-Npu {
    if ($Fake) { return $true }
    pnputil /restart-device $Dev | Out-Null
    if ($LASTEXITCODE -ne 0) { return $false }
    for ($i = 0; $i -lt 20; $i++) {
        if ((Get-PnpDevice -InstanceId $Dev -ErrorAction SilentlyContinue).Status -eq 'OK') { return $true }
        Start-Sleep 1
    }
    return $false
}

$Nenv = @{ CHARSIU_NPU_TRANSPORT = $Drv; CHARSIU_RKNPU_STATS = '1'; CHARSIU_RKNPU_CRUMBS = 'off' }
# One NPU shape, 200 jobs a core: the round's median and the NPU's own time.
function Gemm([string]$k, [string]$n, [hashtable]$more, [string]$tag) {
    $e = $Nenv.Clone()
    foreach ($x in $more.Keys) { $e[$x] = $more[$x] }
    $r = Run $Here 'rk3588_gemm_bench.exe' @('--k', $k, '--n', $n, '--m', '1', '--layout', 'w', '--stream', '4096', '--cores', '3', '--reps', '200') $e "gemm-k$k-n$n-$tag"
    $npu = @([regex]::Matches($r.Text, 'rknpumcdm stages: [1-9]\d* jobs[^\r\n]*?NPU ([0-9.]+)') | ForEach-Object { [double]::Parse($_.Groups[1].Value, $Inv) })
    return [pscustomobject]@{
        Text = $r.Text
        Ok = $r.Code -eq 0 -and $r.Text -match ' PASS ' -and $r.Text -match 'exact: 0 of'
        Round = Last $r.Text 'submit\+wait med ([0-9.]+)'
        Npu = $(if ($npu.Count) { ($npu | Measure-Object -Maximum).Maximum } else { 0.0 })
        Mhz = Last $r.Text 'charsiu rknpu clock: NPU at (\d+) MHz'
    }
}

# ======================= user =======================
if ($Part -eq 'user') {
    if (-not (Test-Path -LiteralPath $Q4File)) { Stop-Here "$Q4File is missing" }
    $all = @(
        @{ n = 'today'; f = $Front; g = 'today'; e = @{}; c = '' },
        @{ n = 'today-3cores'; f = $Front; g = 'today'; e = @{ CHARSIU_NPU3588_CORES = '3' }; c = '' },
        @{ n = 'new'; f = $NewFront; g = 'new'; e = @{}; c = '' },
        @{ n = 'new-cpu'; f = $NewFront; g = 'new'; e = @{}; c = 'answer_on = cpu' }
    )
    $all = @($all | Where-Object { $there = Test-Path -LiteralPath $_.f; if (-not $there) { Say "left out: $($_.n) (no $($_.f))" }; $there })
    if (-not $all.Count) { Stop-Here 'no charsiu.ps1' }
    # each version its own home and its own name of the model: no version reads the
    # other's weight cache or step table. The first arm of a version runs without a cache.
    foreach ($a in $all) {
        $a.home = Join-Path $Dir "home-$($a.g)"
        New-Item -ItemType Directory -Force -Path (Join-Path $a.home 'models') | Out-Null
        $cfg = [IO.File]::ReadAllText((Join-Path (Split-Path -Parent $a.f) 'config.ini'))
        if ($a.c) { $cfg = $cfg -replace '(?m)^\[npu\]\s*$', "[npu]`n$($a.c)" }
        $a.cfg = $cfg
        $a.m = Join-Path (Join-Path $a.home 'models') (Split-Path -Leaf $Q4File)
        if (-not (Test-Path -LiteralPath $a.m)) { New-Item -ItemType HardLink -Path $a.m -Target $Q4File | Out-Null }
        if (-not (Test-Path -LiteralPath $a.m)) { Stop-Here "no hard link to $Q4File in $($a.home): put -Out on its drive" }
    }
    function Plain($a, [string]$name, [string[]]$more) {
        $e = $a.e.Clone(); $e['CHARSIU_HOME'] = $a.home
        [IO.File]::WriteAllText((Join-Path $a.home 'config.ini'), $a.cfg)
        return Run '' $Shell (@('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $a.f, 'run', $a.m, 'Name three colors.') + $more) $e $name
    }
    $what = 'charsiu: rk3588 (?:int4|int8) weights[^\r\n]*|rk3588 NPU per core[^\r\n]*|CPU share of decode calls[^\r\n]*?SDOT\)|\[charsiu\][^\r\n]*'
    $texts = @{}
    Say "-- the plain command on $(Split-Path -Leaf $Q4File); the text at --temp 0, first without a weight cache, then from it"
    $good = @()
    foreach ($a in $all) {
        $ok = $true
        foreach ($pass in 'cold', 'warm') {
            $null = Cool
            $r = Plain $a "$($a.n)-$pass" @('--temp', '0', '-n', '96')
            $body = (("$($r.Stdout)" -replace "`r", '' -split "`n" | Where-Object { $_ -notmatch '^\[.*tok/s' }) -join "`n").Trim()
            if (-not $texts[$a.g]) { $texts[$a.g] = $body }
            $same = $r.Code -eq 0 -and $body.Length -gt 0 -and $body -ceq $texts[$a.g]
            if (-not $same) { $ok = $false; $script:Bad++ }
            Say ('  {0,-13} {1}: {2}' -f $a.n, $pass, $(if ($same) { 'text same' } else { "FAIL: exit $($r.Code), another text than $($a.g)'s first" }))
        }
        foreach ($l in @([regex]::Matches($r.Text, $what) | ForEach-Object { $_.Value.Trim() } | Select-Object -Unique)) { Say "      $l" }
        if ($ok) { $good += $a }
    }
    Say "-- the plain command, $Reps runs an arm"
    $rows = @()
    for ($i = 1; $i -le $Reps; $i++) {
        for ($j = 0; $j -lt $good.Count; $j++) {
            $a = $good[($i - 1 + $j) % $good.Count]
            $t = Cool
            $c = Cpu-Mhz
            $r = Plain $a "$($a.n)-r$i" @()
            $gen = Last $r.Text 'gen \d+ tok in \d+ ms, ([0-9.]+) tok/s'
            $n = Last $r.Text 'gen (\d+) tok in'
            if ($r.Code -ne 0 -or $gen -le 0) { $script:Bad++ }
            $rows += [pscustomobject]@{ arm = $a.n; rep = $i; gen = $gen; tokens = $n; cpu = $c; before = $t; after = Temp }
            Say ('  {0,-13} r{1} {2,6} tok/s over {3} tokens  CPU {4} MHz  {5} to {6} C{7}' -f $a.n, $i, (F $gen '0.00'), $n, $c, (F $t '0.0'), (F $rows[-1].after '0.0'), $(if ($r.Code -ne 0 -or $gen -le 0) { "  FAIL (exit $($r.Code))" } else { '' }))
        }
    }
    $rows | Export-Csv -Path (Join-Path $Dir 'runs.csv') -NoTypeInformation
    Say ''
    Say '| Plain command | tok/s, median (range) |'
    Say '|---|---|'
    foreach ($a in $good) {
        $v = @($rows | Where-Object { $_.arm -eq $a.n } | ForEach-Object { $_.gen })
        Say ('| {0} | {1} ({2} to {3}) |' -f $a.n, (F (Median $v) '0.00'), (F ($v | Measure-Object -Minimum).Minimum '0.00'), (F ($v | Measure-Object -Maximum).Maximum '0.00'))
    }
}

# ======================= memory =======================
if ($Part -eq 'memory') {
    Say "-- CPU reads (charsiu_membw, 256 MB); Linux on this board: 17.2 GB/s one big core, 26.2 four"
    foreach ($c in @(@(1, 0x10, 'one big core'), @(4, 0xF0, 'four big cores'))) {
        $v = @()
        for ($i = 1; $i -le $Reps; $i++) {
            $r = Run $Here 'charsiu_membw.exe' @() @{ CHARSIU_THREADS = "$($c[0])"; CHARSIU_SECONDS = '3'; CHARSIU_MB = '256' } "membw-$($c[0])-r$i" $c[1]
            $v += Last $r.Text ': ([0-9.]+) GB/s'
        }
        Say ('  {0,-15} {1} GB/s ({2})' -f $c[2], (F (Median $v) '0.00'), (($v | ForEach-Object { F $_ '0.00' }) -join ' '))
    }
    Say '-- one int8 job a core, K1024 N6144 (6.3 MB of weights a round); Linux: 271 us the whole round'
    $med = @{}
    $was = $null
    if (-not $Fake) { $was = (Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Enum\$Dev\Device Parameters" -ErrorAction SilentlyContinue).NpuClock }
    Say "NpuClock before: '$was'"
    try {
        foreach ($clk in 1, 0, 1, 0) {
            if (-not (Set-Param 'NpuClock' $clk)) { Stop-Here "NpuClock $clk was not written" }
            if (-not (Restart-Npu)) { Stop-Here 'the NPU device did not restart' }
            for ($i = 1; $i -le $Reps; $i++) {
                $t = Cool
                $g = Gemm '1024' '6144' @{} "clk$clk-r$i"
                if (-not $g.Ok) { $script:Bad++ }
                if (-not $med["$clk"]) { $med["$clk"] = @() }
                $med["$clk"] += $(if ($g.Npu -gt 0) { $g.Npu } else { $g.Round })
                Say ('  NpuClock {0}: NPU {1} MHz, round {2} us, NPU itself {3} us, {4} C{5}' -f $clk, $g.Mhz, (F $g.Round '0'), (F $g.Npu '0.0'), (F $t '0.0'), $(if ($g.Ok) { '' } else { '  FAIL: a wrong result or no PASS' }))
            }
        }
    } finally {
        $ok = (Set-Param 'NpuClock' $was) -and (Restart-Npu)
        Say "NpuClock back to '$was' and the device restarted: $ok"
    }
    $a = Median $med['1']; $b = Median $med['0']
    if ($a -gt 0) {
        $q = $b / $a
        Say ("750 MHz over 1 GHz: {0} (1.33: clock bound; 1.00: memory bound). Weights at 1 GHz: {1} GB/s" -f (F $q '0.00'), (F (6291.456 / $a) '0.0'))
    }
}

# ======================= round =======================
if ($Part -eq 'round') {
    if ($Drv -ne 'mcdm') { Stop-Here 'this part needs rknpumcdm.sys' }
    $sum = @{ '0' = @(); '1' = @() }
    foreach ($on in '0', '1', '1', '0', '0', '1') {
        $t = Cool
        $g = Gemm '1024' '1024' @{ CHARSIU_MCDM_ROUND = $on } "round$on-$($sum[$on].Count)"
        $sum[$on] += $g.Round
        $line = LineOf $g.Text 'rknpumcdm rounds:[^\r\n]*'
        $no = LineOf $g.Text '[^\r\n]*(a round of \d+ jobs in one D3DKMTRender failed|takes no rounds|sent in a round, did not end)[^\r\n]*'
        Say ('  one call a round {0}: {1} us, {2} C  {3}{4}' -f $(if ($on -eq '1') { 'ON ' } else { 'off' }), (F $g.Round '0'), (F $t '0.0'), $line, $(if ($g.Ok) { '' } else { '  FAIL' }))
        if (-not $g.Ok) { $script:Bad++ }
        if ($no) { Say "    $no"; Say 'RESULT: Windows does not take it; leave the arm round out of -Part decode'; exit 2 }
        if ($on -eq '1' -and $line -notmatch 'rounds: [1-9]') { Say 'RESULT: no round was sent, so nothing was measured'; exit 2 }
    }
    Say ('off {0} us, on {1} us (medians)' -f (F (Median $sum['0']) '0'), (F (Median $sum['1']) '0'))
}

# ======================= decode, big =======================
if ($Part -eq 'decode' -or $Part -eq 'big') {
    foreach ($f in $Model, (Join-Path $Here 'charsiu_run.exe'), (Join-Path $Here 'charsiu_ppl.exe'), (Join-Path $Here 'long.txt')) {
        if (-not (Test-Path -LiteralPath $f)) { Stop-Here "$f is missing" }
    }
    $Table = "$Model.aclip"
    if (-not (Test-Path -LiteralPath $Table)) { Stop-Here "$Table is missing: int4 without its step table is another text" }
    # charsiu's own rule, as `charsiu` gets it: int4 with the table, eight bits on the layers it names
    $W4 = @{ CHARSIU_NPU_W4_GROUP = '1024'; CHARSIU_NPU_KMAX = '1024' }
    $W8 = @{ CHARSIU_NPU3588_W4 = '0'; CHARSIU_NPU_W4V = '0' }
    # name, group (one text a group; the first arm of a group is its base), what is changed
    $all = @(
        @{ n = 'int4'; g = 'int4'; w = $W4; e = @{} },
        @{ n = 'int4-old'; g = 'int4'; w = $W4; e = @{}; bin = $OldBin },
        @{ n = 'int4-cpu50'; g = 'int4'; w = $W4; e = @{ CHARSIU_NPU3588_CPU_FRAC = '0.5' } },
        @{ n = 'int4-cpu100'; g = 'int4'; w = $W4; e = @{ CHARSIU_NPU3588_CPU_FRAC = '1' } },
        @{ n = 'int4-round'; g = 'int4'; w = $W4; e = @{ CHARSIU_MCDM_ROUND = '1' } },
        @{ n = 'int8'; g = 'int8'; w = $W8; e = @{} },
        @{ n = 'int8-cpu100'; g = 'int8'; w = $W8; e = @{ CHARSIU_NPU3588_CPU_FRAC = '1' } },
        @{ n = 'cpu-gguf'; g = 'cpu-gguf'; w = $W8; e = @{ CHARSIU_NPU3588_DECODE_CPU = '1' }; m = $Q4File }
    )
    if ($Part -eq 'big') { $all = @($all | Where-Object { $_.n -in 'int4', 'int4-cpu50', 'int4-cpu100' }) }
    $Arms = @($Arms | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
    foreach ($a in $Arms) { if (@($all | ForEach-Object { $_.n }) -notcontains $a) { Stop-Here "no arm '$a'" } }
    if ($Arms.Count) { $all = @($all | Where-Object { $Arms -contains $_.n }) }
    if ($Drv -ne 'mcdm') { $all = @($all | Where-Object { $_.n -ne 'int4-round' }) }
    foreach ($a in $all) {
        if (-not $a.bin) { $a.bin = $Here }
        if (-not $a.m) { $a.m = $Model }
    }
    $all = @($all | Where-Object {
        $there = (Test-Path -LiteralPath $_.m) -and (Test-Path -LiteralPath (Join-Path $_.bin 'charsiu_run.exe'))
        if (-not $there) { Say "left out: $($_.n) (no $($_.m) or no $($_.bin)\charsiu_run.exe)" }
        $there })
    if (-not $all.Count) { Stop-Here 'no arm left' }

    $Prompt = Join-Path $Dir 'prompt540.txt'
    $b = [IO.File]::ReadAllBytes((Join-Path $Here 'long.txt'))
    [IO.File]::WriteAllBytes($Prompt, [byte[]]($b[0..539]))
    function Env-Of($a) {
        $e = $Nenv.Clone()
        $e['CHARSIU_NO_WCACHE'] = '1'; $e['CHARSIU_NPU'] = '1'; $e['CHARSIU_NPU_QUANT'] = '1'; $e['CHARSIU_NPU3588_CORES'] = '3'
        foreach ($k in $a.w.Keys) { $e[$k] = $a.w[$k] }
        foreach ($k in $a.e.Keys) { $e[$k] = $a.e[$k] }
        return $e
    }

    # ---- the logits first: a wrong arm is not timed
    Say "-- logits (charsiu_ppl, 64 tokens of long.txt); one hash a group"
    $fnv = @{}
    $good = @()
    foreach ($a in $all) {
        $null = Cool
        $r = Run $a.bin 'charsiu_ppl.exe' @($a.m, (Join-Path $Here 'long.txt'), '-n', '64') (Env-Of $a) "ppl-$($a.n)"
        $h = [regex]::Match($r.Text, 'logits fnv64 ([0-9a-f]{16})').Groups[1].Value
        $ref = Last $r.Text 'rk3588 NPU(?: \(simulated\))?: \d+ calls[^\r\n]*?(\d+) refused to the CPU'
        if (-not $fnv[$a.g]) { $fnv[$a.g] = $h }
        $same = $h -and $h -eq $fnv[$a.g]
        Say ('  {0,-12} {1}  refused {2}{3}' -f $a.n, $(if ($h) { $h } else { 'none' }), $ref, $(if ($same) { '' } else { "  FAIL: not $($fnv[$a.g]); this arm is not timed" }))
        if ($same) { $good += $a } else { $script:Bad++ }
    }

    # ---- the speed, the order turned by one arm a round
    Say "-- $Tokens tokens after a 127-token prompt, 4 threads, no speculation; $Reps runs an arm"
    $rows = @()
    $texts = @{}
    for ($i = 1; $i -le $Reps; $i++) {
        for ($j = 0; $j -lt $good.Count; $j++) {
            $a = $good[($i - 1 + $j) % $good.Count]
            $t = Cool
            $c = Cpu-Mhz
            $r = Run $a.bin 'charsiu_run.exe' @($a.m, '-n', "$Tokens", '-t', '4', '--spec', '0', '-f', $Prompt) (Env-Of $a) "$($a.n)-r$i"
            $body = ("$($r.Stdout)" -replace "`r", '' -split "`n" | Where-Object { $_ -notmatch 'tok/s|^\[' }) -join "`n"
            if (-not $texts[$a.g]) { $texts[$a.g] = $body }
            $row = [pscustomobject]@{
                arm = $a.n; group = $a.g; rep = $i
                gen = Last $r.Text 'gen \d+ tok in \d+ ms, ([0-9.]+) tok/s'
                prompt = Last $r.Text 'prompt \d+ tok in (\d+) ms'
                mhz = Last $r.Text 'charsiu rknpu clock: NPU at (\d+) MHz'
                cpu = $c; before = $t; after = Temp
                refused = Last $r.Text 'rk3588 NPU(?: \(simulated\))?: \d+ calls[^\r\n]*?(\d+) refused to the CPU'
                same = $body.Trim().Length -gt 0 -and $body -ceq $texts[$a.g]
                w4 = $a.g -ne 'int4' -or $r.Text -match 'charsiu: rk3588 int4 weights'
                sent = $a.n -ne 'int4-round' -or $r.Text -match 'rknpumcdm rounds: [1-9]\d* in one'
                ok = $false
            }
            $row.ok = $r.Code -eq 0 -and $row.gen -gt 0 -and $row.refused -eq 0 -and $row.same -and $row.w4 -and $row.sent -and $r.Text -cnotmatch 'OFF after a failure|TIMED OUT after'
            if (-not $row.ok) { $script:Bad++ }
            $rows += $row
            Say ('  {0,-12} r{1} {2,6} tok/s  prompt {3} ms  NPU {4} MHz  CPU {5} MHz  {6} to {7} C  text {8}{9}' -f $a.n, $i, (F $row.gen '0.00'), $row.prompt, $row.mhz, $c, (F $t '0.0'), (F $row.after '0.0'), $(if ($row.same) { 'same' } else { 'DIFFERENT' }), $(if ($row.ok) { '' } else { "  FAIL (exit $($r.Code), refused $($row.refused), 4-bit $($row.w4), rounds sent $($row.sent))" }))
        }
    }
    $rows | Export-Csv -Path (Join-Path $Dir 'runs.csv') -NoTypeInformation

    Say ''
    Say '| Arm | tok/s, median (range) | against its base | prompt ms | text | verdict |'
    Say '|---|---|---|---|---|---|'
    foreach ($a in $good) {
        $mine = @($rows | Where-Object { $_.arm -eq $a.n })
        $first = @($good | Where-Object { $_.g -eq $a.g })[0].n
        $base = @($rows | Where-Object { $_.arm -eq $first })
        $v = @($mine | ForEach-Object { $_.gen }); $w = @($base | ForEach-Object { $_.gen })
        $m = Median $v; $mb = Median $w
        $lo = ($v | Measure-Object -Minimum).Minimum; $hi = ($v | Measure-Object -Maximum).Maximum
        $blo = ($w | Measure-Object -Minimum).Minimum; $bhi = ($w | Measure-Object -Maximum).Maximum
        $ok = -not @($mine | Where-Object { -not $_.ok }).Count
        $verdict = if (-not $ok) { 'FAIL' } elseif ($a.n -eq $first) { 'base' } `
            elseif ($v.Count -lt 3) { 'too few runs' } `
            elseif ($m -ge 1.05 * $mb -and $lo -gt $bhi) { 'faster' } `
            elseif ($m -le 0.95 * $mb -and $hi -lt $blo) { 'slower' } else { 'no difference shown' }
        Say ('| {0} | {1} ({2} to {3}) | {4} | {5} | {6} | {7} |' -f $a.n, (F $m '0.00'), (F $lo '0.00'), (F $hi '0.00'),
            $(if ($mb -gt 0) { "$(F (100.0 * ($m / $mb - 1.0)) '+0.0;-0.0;0.0') %" } else { '?' }),
            (F (Median @($mine | ForEach-Object { $_.prompt })) '0'), $(if ($ok) { 'same' } else { 'see above' }), $verdict)
    }
}

Say ''
Say "RESULT: $(if ($script:Bad) { "$script:Bad FAILED, see above" } else { 'every result right' }); files in $Dir"
exit $(if ($script:Bad) { 1 } else { 0 })
