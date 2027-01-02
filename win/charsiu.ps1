# charsiu.ps1 - the charsiu front door on Windows on Arm
#
# The same commands as charsiu's front door on Linux (scripts/charsiu and the
# charsiu-* scripts it dispatches to), for the Windows build in this
# repository. bin\charsiu.cmd runs it, so `charsiu` works from cmd and from
# PowerShell whatever the execution policy says.
#
#   charsiu                      a conversation, or the guided setup when no model is here
#   charsiu "what is a bandgap"  ask once and exit
#   charsiu -p "..."             print mode (a completion, no chat template)
#   charsiu run MODEL [PROMPT]   use a particular model
#   charsiu pull [NAME]          fetch one (sha256 and the gate checked); no NAME lists them
#   charsiu list | ls            what is here
#   charsiu rm [-f] NAME         delete one, and its weight cache
#   charsiu show [MODEL]         what it is, and whether it can run here
#   charsiu ps                   is anything running, and what the NPU is doing
#   charsiu bench                tokens per second on this board
#   charsiu doctor               what works and what does not
#   charsiu serve [--port N]     the OpenAI compatible endpoint, on 127.0.0.1
#   charsiu update               fetch the latest release and reinstall
#   charsiu setup                the guided screen, on purpose
#
# Where things live (Linux in brackets):
#   config   %LOCALAPPDATA%\charsiu\config.ini   [~/.charsiu/config.ini]
#   models   %LOCALAPPDATA%\charsiu\models       [~/.charsiu/models]
#   programs this script's folder, %LOCALAPPDATA%\Programs\charsiu by default
# CHARSIU_HOME, CHARSIU_CONFIG and CHARSIU_MODELS move them, as on Linux.
#
# Written for Windows PowerShell 5.1, which is what Windows 11 23H2 has.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only

$ErrorActionPreference = 'Stop'
$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$Self = 'charsiu'

# ---- where things live -------------------------------------------------------

function Get-LocalAppData {
    if ($env:LOCALAPPDATA) { return $env:LOCALAPPDATA }
    return [Environment]::GetFolderPath('LocalApplicationData')
}
$CharsiuHome = if ($env:CHARSIU_HOME) { $env:CHARSIU_HOME } else { Join-Path (Get-LocalAppData) 'charsiu' }
$Conf = if ($env:CHARSIU_CONFIG) { $env:CHARSIU_CONFIG } else { Join-Path $CharsiuHome 'config.ini' }
$Models = if ($env:CHARSIU_MODELS) { $env:CHARSIU_MODELS } else { Join-Path $CharsiuHome 'models' }
$BinDir = if ($env:CHARSIU_BIN_DIR) { $env:CHARSIU_BIN_DIR } else { $Here }
$HF = if ($env:HF_ENDPOINT) { $env:HF_ENDPOINT.TrimEnd('/') } else { 'https://huggingface.co' }
$NpuInstance = 'ACPI\RKCP3576\0'
$Version = 'unknown'
$vf = Join-Path $Here 'VERSION'
if (Test-Path $vf) { $Version = (Get-Content $vf -TotalCount 1).Trim() }

function Say($m)  { [Console]::Error.WriteLine("[charsiu] $m") }
function Warn($m) { [Console]::Error.WriteLine("[charsiu] WARN: $m") }
function Die($m, $code = 1) { [Console]::Error.WriteLine("${Self}: $m"); exit $code }

# ---- the config --------------------------------------------------------------
#
# The same ini as on Linux, read and written the same way: a value is replaced
# where it is, a missing key goes at the end of its own section, comments
# survive.

function Get-Ini([string]$Section, [string]$Key, [string]$File = $Conf) {
    if (-not (Test-Path -LiteralPath $File)) { return '' }
    $cur = ''
    foreach ($line in [IO.File]::ReadAllLines($File)) {
        if ($line -match '^\s*\[(.*)\]\s*$') { $cur = $Matches[1].Trim(); continue }
        if ($cur -ne $Section) { continue }
        if ($line -match '^\s*([^=#;]+?)\s*=(.*)$') {
            if ($Matches[1] -eq $Key) {
                $v = $Matches[2] -replace '\s#.*$', ''
                return $v.Trim()
            }
        }
    }
    return ''
}

function Set-Ini([string]$Section, [string]$Key, [string]$Value, [string]$File = $Conf) {
    $dir = Split-Path -Parent $File
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    $lines = @()
    if (Test-Path -LiteralPath $File) { $lines = @([IO.File]::ReadAllLines($File)) }
    $out = New-Object System.Collections.Generic.List[string]
    $cur = ''; $done = $false; $seen = $false
    foreach ($line in $lines) {
        if ($line -match '^\s*\[(.*)\]\s*$') {
            if ($cur -eq $Section -and -not $done) { $out.Add("$Key = $Value"); $done = $true }
            $cur = $Matches[1].Trim()
            if ($cur -eq $Section) { $seen = $true }
            $out.Add($line); continue
        }
        if ($cur -eq $Section -and -not $done -and $line -match '^\s*([^=#;]+?)\s*=') {
            if ($Matches[1] -eq $Key) { $out.Add("$Key = $Value"); $done = $true; continue }
        }
        $out.Add($line)
    }
    if (-not $done) {
        if ($cur -eq $Section) { $out.Add("$Key = $Value") }
        elseif (-not $seen) { $out.Add(''); $out.Add("[$Section]"); $out.Add("$Key = $Value") }
    }
    # no BOM: the ini is shared with tools that read it as UTF-8 or ASCII
    [IO.File]::WriteAllLines($File, $out.ToArray(), (New-Object System.Text.UTF8Encoding($false)))
}

function Test-Yes([string]$v) { return @('yes', '1', 'true', 'on') -contains $v.ToLowerInvariant() }

# ---- programs ----------------------------------------------------------------

function Find-Exe([string]$Name) {
    foreach ($d in @($BinDir, (Join-Path $Here '..\port\build\win'))) {
        $p = Join-Path $d "$Name.exe"
        if (Test-Path -LiteralPath $p) { return (Resolve-Path -LiteralPath $p).Path }
    }
    $c = Get-Command "$Name.exe" -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    return ''
}

function Need-Exe([string]$Name) {
    $p = Find-Exe $Name
    if (-not $p) {
        Die "cannot find '$Name.exe'. Looked in $BinDir and on PATH; reinstall with charsiu-install.ps1, or set CHARSIU_BIN_DIR." 127
    }
    return $p
}

function Get-Curl {
    if ($env:SystemRoot) {
        $w = Join-Path $env:SystemRoot 'System32\curl.exe'
        if (Test-Path -LiteralPath $w) { return $w }
    }
    $c = Get-Command curl -CommandType Application -ErrorAction SilentlyContinue
    if ($c) { return ($c | Select-Object -First 1).Source }
    return ''
}

function Need-Curl {
    $c = Get-Curl
    if (-not $c) { Die 'curl.exe is missing (it ships with Windows 10 1803 and later)' }
    return $c
}

# Run a program and hand back what it printed, both streams, as text. NOT
# `& exe 2>&1`: Windows PowerShell turns every stderr line into an error
# record, and under ErrorActionPreference Stop the first one ends the script.
function Invoke-Captured([string]$Exe, [string[]]$ArgList) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $Exe
    $psi.Arguments = (($ArgList | ForEach-Object { Quote-Arg $_ }) -join ' ')
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
    $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
    $p = [Diagnostics.Process]::Start($psi)
    $err = $p.StandardError.ReadToEndAsync()
    $out = $p.StandardOutput.ReadToEnd()
    $p.WaitForExit()
    return [pscustomobject]@{ Code = $p.ExitCode; Out = $out; Err = $err.Result }
}

# The quoting CommandLineToArgvW undoes: what the CRT's argv parser reads back.
function Quote-Arg([string]$a) {
    if ($a -ne '' -and $a -notmatch '[\s"]') { return $a }
    $b = $a -replace '(\\*)"', '$1$1\"'
    $b = $b -replace '(\\+)$', '$1$1'
    return '"' + $b + '"'
}

# Start a program in THIS console and wait for it, with its exit code.
# Through the Process class rather than `& exe @args`, because Windows
# PowerShell 5.1 passes an argument holding a double quote to a native
# program wrongly, and a prompt may hold one.
function Invoke-Here([string]$Exe, [string[]]$ArgList) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $Exe
    $psi.Arguments = (($ArgList | ForEach-Object { Quote-Arg $_ }) -join ' ')
    $psi.UseShellExecute = $false
    $p = [Diagnostics.Process]::Start($psi)
    $p.WaitForExit()
    return $p.ExitCode
}

# ---- models ------------------------------------------------------------------

function Get-ModelDirs {
    $d = @()
    if (Test-Path -LiteralPath $Models) { $d += (Resolve-Path -LiteralPath $Models).Path }
    return $d
}

function Get-AllModels {
    $r = @()
    foreach ($d in Get-ModelDirs) {
        $r += Get-ChildItem -LiteralPath $d -Filter '*.gguf' -File -ErrorAction SilentlyContinue |
              Where-Object { $_.Name -notlike 'mmproj-*' } | ForEach-Object { $_.FullName }
    }
    return , $r
}

function Resolve-Model([string]$Name) {
    if (-not $Name) { return '' }
    if (Test-Path -LiteralPath $Name -PathType Leaf) { return (Resolve-Path -LiteralPath $Name).Path }
    foreach ($d in Get-ModelDirs) {
        foreach ($c in @((Join-Path $d $Name), (Join-Path $d "$Name.gguf"))) {
            if (Test-Path -LiteralPath $c -PathType Leaf) { return $c }
        }
    }
    # a zoo name, so `charsiu run qwen3-0.6b-q4` means what `charsiu pull` called it
    $z = Get-Zoo | Where-Object { $_.Name -eq $Name } | Select-Object -First 1
    if ($z) {
        $c = Join-Path $Models $z.File
        if (Test-Path -LiteralPath $c -PathType Leaf) { return $c }
    }
    return ''
}

function Get-CurrentModel { return (Get-Ini 'model' 'path') }

# The model a run uses: the one named, else the config's, else the only one
# here. The same order and the same messages as the Linux runner.
function Select-Model([string]$Named, [switch]$Quiet) {
    $m = $Named
    if (-not $m) { $m = Get-CurrentModel }
    $r = Resolve-Model $m
    if ($r) { return $r }
    $all = Get-AllModels
    if ($all.Count -eq 1) {
        if ($m -and -not $Quiet) { Say "$m is not here; using the only model here, $(Split-Path -Leaf $all[0])" }
        elseif (-not $Quiet) { Say "using the only model here, $(Split-Path -Leaf $all[0])" }
        return $all[0]
    }
    if ($all.Count -gt 1) {
        [Console]::Error.WriteLine("${Self}: the configured model is not here. $($all.Count) models are:")
        foreach ($f in $all) { [Console]::Error.WriteLine("  $(Split-Path -Leaf $f)") }
        Die "pick one with:  charsiu run NAME"
    }
    if ($m) { Die "$m does not exist (charsiu pull fetches one)" }
    Die "no model set and none here. Try: charsiu pull"
}

# ---- the zoo -----------------------------------------------------------------
#
# zoo.txt is charsiu's own list (scripts/charsiu-get), extracted when the
# package is built, so Windows and Linux offer the same models.

function Get-Zoo {
    $f = Join-Path $Here 'zoo.txt'
    if (-not (Test-Path -LiteralPath $f)) { return @() }
    $rows = @()
    foreach ($l in [IO.File]::ReadAllLines($f)) {
        if (-not $l -or $l.StartsWith('#')) { continue }
        $p = $l.Split('|')
        while ($p.Count -lt 7) { $p += '' }
        $rows += [pscustomobject]@{
            Name = $p[0]; Repo = $p[1]; File = $p[2]; MB = [int]$p[3]; Note = $p[4]
            Mmproj = $p[5]; MmprojMB = $(if ($p[6]) { [int]$p[6] } else { 0 })
        }
    }
    return $rows
}

# ---- the NPU -----------------------------------------------------------------

function Test-Admin {
    try {
        $id = [Security.Principal.WindowsIdentity]::GetCurrent()
        return (New-Object Security.Principal.WindowsPrincipal($id)).IsInRole(
            [Security.Principal.WindowsBuiltInRole]::Administrator)
    } catch { return $false }
}

# What PnP says about ACPI\RKCP3576: absent (the firmware does not publish it:
# "NPU (experimental)" is off in setup), present with a problem (no driver, or
# the driver failed), or started.
# Asked once a start: the device list takes Windows a second, and the list of
# signed drivers, which only doctor and config show, five.
$script:NpuDevice = $null
function Get-NpuDevice([switch]$WithDriver) {
    if ($script:NpuDevice -and ($script:NpuDevice.Driver -or -not $WithDriver)) { return $script:NpuDevice }
    $script:NpuDevice = Read-NpuDevice $WithDriver
    return $script:NpuDevice
}
function Read-NpuDevice([bool]$WithDriver) {
    $r = [pscustomobject]@{ Present = $false; Started = $false; Problem = 0; Status = ''; Driver = ''; UserAccess = $false; Iommu = $true; Known = $false; Id = ''; Sddl = ''; Mcdm = $false }
    try {
        $d = Get-CimInstance Win32_PnPEntity -ErrorAction Stop | Where-Object { ($_.DeviceID -like 'ACPI\RKCP3576\*' -or $_.DeviceID -like 'ACPI\RKCP3588\*') } -ErrorAction Stop | Select-Object -First 1
    } catch { return $r }
    $r.Known = $true
    if (-not $d) { return $r }
    $r.Present = $true
    $r.Id = [string]$d.DeviceID
    # the security PnP applies to the device stack (rknpu.inf's Security)
    try { $r.Sddl = [string](Get-PnpDeviceProperty -InstanceId $r.Id -KeyName 'DEVPKEY_Device_SecuritySDS' -ErrorAction Stop).Data } catch { }
    $r.Problem = [int]$d.ConfigManagerErrorCode
    $r.Started = ($r.Problem -eq 0 -and $d.Status -eq 'OK')
    $r.Status = $d.Status
    try {
        $s = $null
        if ($WithDriver) { $s = Get-CimInstance Win32_PnPSignedDriver -ErrorAction Stop | Where-Object { ($_.DeviceID -like 'ACPI\RKCP3576\*' -or $_.DeviceID -like 'ACPI\RKCP3588\*') } -ErrorAction Stop | Select-Object -First 1 }
        if ($s) { $r.Driver = "$($s.DriverVersion)  $($s.InfName)" }
        # rknpumcdm (the RK3588's MCDM driver): any user may open it, through D3DKMT
        try { if ((Get-PnpDeviceProperty -InstanceId $r.Id -KeyName 'DEVPKEY_Device_Service' -ErrorAction Stop).Data -eq 'rknpumcdm') { $r.Mcdm = $true } } catch { }
    } catch { }
    $k = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($r.Id)\Device Parameters"
    try {
        $p = Get-ItemProperty -Path $k -ErrorAction Stop
        if ($p.PSObject.Properties['UserAccess'] -and $p.UserAccess -eq 1) { $r.UserAccess = $true }
        if ($p.PSObject.Properties['M6Iommu'] -and $p.M6Iommu -eq 0) { $r.Iommu = $false }
    } catch { }
    return $r
}

# Say, before a run, the one thing that makes the NPU quietly not happen.
# charsiu itself falls back to the CPU and says why on its own; this adds what
# to do about it, once, in words.
function Write-NpuHint {
    if ($env:CHARSIU_NO_NPU_HINT) { return }
    if ((Get-Ini 'npu' 'enable') -and -not (Test-Yes (Get-Ini 'npu' 'enable'))) { return }
    $d = Get-NpuDevice
    if (-not $d.Present) {
        Warn "no NPU device: enable 'NPU (experimental)' in the firmware setup. This run uses the CPU."
    } elseif (-not $d.Started) {
        Warn "the NPU has no working driver (problem $($d.Problem)). charsiu-install.ps1 --driver, from an administrator PowerShell, stages rknpu.sys. This run uses the CPU."
    } elseif (-not $d.Mcdm -and -not (Test-Admin) -and -not $d.UserAccess) {
        Warn "rknpu.sys lets only administrators use the NPU here. Run charsiu-install.ps1 once from an administrator PowerShell (it lets ordinary users use the NPU, then restart), or run this from an administrator terminal. This run uses the CPU."
    }
}

# The six variables that decide whether a decode reaches the NPU, from the
# config. An exported CHARSIU_* wins, as on Linux (env_default).
$script:Inherited = @()
function Set-EnvDefault([string]$Name, [string]$Value) {
    if (Test-Path "Env:$Name") { $script:Inherited += $Name; return }
    Set-Item -Path "Env:$Name" -Value $Value
}

# RK3576: the models that keep charsiu's 8-bit layers unless the user says
# otherwise: charsiu's chat check (tests/chat_quality.sh, 30 replies) fails
# them with every layer at 4 bits and passes them with its mix. Better answers
# are worth about 10 % of the speed. Good replies at 4 bits and with the mix
# (docs/rk3576-notes.md there), and tokens a second on a TaishanPi 3M with
# charsiu c42e2f3, the one before, and with the mix:
#   gemma-3-1b    26 -> 28   14.9 -> 16.8
#   Qwen3-0.6B    26 -> 30   25.5 -> 23.1
#   SmolLM2-1.7B  26 -> 28   11.9 -> 10.9
# By file name: the check ran on these files, and charsiu's mix for Qwen3-0.6B
# is for this one only.
$NeedsAccurate = @(
    'gemma-3-1b-it-Q4_0.gguf'
    'Qwen3-0.6B-Q8_0.gguf'
    'SmolLM2-1.7B-Instruct-Q4_0.gguf'
)

# RK3588: the models that run with 8-bit weights unless the user says int4.
# Qwen3-0.6B Q4_0 gave the right answer to 16 of 30 short questions with 4-bit
# weights and to 22 with 8-bit ones, at 34.5 and 27.9 tokens a second
# (TaishanPi 4M, 2026-12-31). Llama 3.2 1B Q4_0: 30 with 4-bit, 27 with 8-bit.
$Prefer8Bit = @(
    'Qwen3-0.6B-Q4_0.gguf'
)

# RK3576: the models that see pictures and describe them poorly with 4-bit
# weights. SmolVLM-256M stayed vague or repeated itself with them, and was
# right about five of five pictures with 8 bits, at 35 instead of 42 tokens a
# second (TaishanPi 3M, 2027-01-02).
$Sees8Bit = @(
    'SmolVLM-256M-Instruct-Q8_0.gguf'
)

function Set-RunEnvironment([string]$Model = '') {
    # Where charsiu remembers the checksum of a model that has a step table. It
    # looks in XDG_CACHE_HOME, or in .cache under HOME; Windows has neither, or
    # a HOME (SSH, Git) with no .cache in it. It then read the whole file at
    # every start, 18 s for 800 MB from an eMMC.
    if (-not $env:XDG_CACHE_HOME) {
        $sums = Join-Path $CharsiuHome 'cache'
        try { New-Item -ItemType Directory -Force -Path (Join-Path $sums 'charsiu') | Out-Null; $env:XDG_CACHE_HOME = $sums } catch { }
    }
    $npu = Get-Ini 'npu' 'enable'; if (-not $npu) { $npu = 'yes' }
    $ks = Get-Ini 'npu' 'kslice'; if (-not $ks) { $ks = '1024' }
    $mx = Get-Ini 'npu' 'maxn'; if (-not $mx) { $mx = '262144' }
    $co = Get-Ini 'npu' 'coef_elems'; if (-not $co) { $co = '65536' }
    # WITH THE NPU OFF, NONE OF ITS SETTINGS. charsiu honours the int4 ones on
    # the CPU too and imitates the NPU there, at a fraction of the CPU's own
    # speed: under 1 token a second for Qwen2.5-1.5B on a TaishanPi 3M, with
    # CHARSIU_NPU=0 in the environment and the rest set here (2026-12-24).
    # The same for a board whose NPU has no driver, as charsiu's front door
    # does it on Linux.
    $dev = $null
    if ($env:CHARSIU_NPU -eq '0') { $npu = 'no' }
    elseif (Test-Yes $npu) {
        $dev = Get-NpuDevice
        if (-not $env:CHARSIU_NPU -and $dev.Known -and -not $dev.Started) { $npu = 'no'; Set-EnvDefault CHARSIU_NPU 0 }
    }
    if (Test-Yes $npu) {
        Set-EnvDefault CHARSIU_NPU 1
        Set-EnvDefault CHARSIU_NPU_QUANT 1
        # the int4 step tables charsiu makes itself (int4_prepare.c): for this
        # user, beside the models folder
        Set-EnvDefault CHARSIU_ACLIP_DIR (Get-AclipDir)
        # yes is what charsiu's own configs were installed with, so nobody
        # chose it: like auto, and like nothing, charsiu decides.
        $cal = "$(Get-Ini 'npu' 'aclip_selfcal')".Trim().ToLowerInvariant()
        if ($cal -eq 'always') { Set-EnvDefault CHARSIU_ACLIP_SELFCAL 1 }
        elseif ($cal -and $cal -ne 'auto' -and -not (Test-Yes $cal)) { Set-EnvDefault CHARSIU_ACLIP_SELFCAL 0 }
        if (Test-Yes (Get-Ini 'npu' 'plain_int4')) { Set-EnvDefault CHARSIU_NPU_W4_ACLIP 0 }
        $is3588 = $dev.Id -like 'ACPI\RKCP3588\*'
        if (-not $is3588) {
            $w = "$(Get-Ini 'npu' 'weights')".Trim().ToLowerInvariant()
            if ($w -eq 'int8') {
                Set-EnvDefault CHARSIU_NPU_W4V 0
                Say 'rk3576: int8 weights, because [npu] weights = int8'
            } elseif ($w -ne 'int4' -and $Model -and $Sees8Bit -contains [IO.Path]::GetFileName($Model)) {
                Set-EnvDefault CHARSIU_NPU_W4V 0
                Set-EnvDefault CHARSIU_MEM_SHARE 60
                Say 'rk3576: 8-bit weights, because this model describes pictures better with them; [npu] weights = int4 is faster'
            } else {
                Set-EnvDefault CHARSIU_NPU_W4V 1
                # int4 answers best with the model's step table: the published
                # one, if there is one
                if ($Model -and $env:CHARSIU_NPU_W4V -eq '1' -and -not (Test-Path Env:CHARSIU_NPU_W4_ACLIP)) { Get-RunTable $Model }
                # Windows pages other programs out for a model. So one that
                # needs at most 60 % of the board's memory runs whole on the
                # NPU, also with a browser open and next to nothing free. By
                # what is free it would run on the CPU, a quarter as fast.
                Set-EnvDefault CHARSIU_MEM_SHARE 60
                # Every layer at 4 bits, or some at 8 bits where charsiu has a
                # choice for the model: more accurate, slower, more memory.
                # [npu] accurate = yes or no decides, and CHARSIU_ACCURATE from
                # Charsiu Desktop before it; without either, $NeedsAccurate.
                # "none", because PowerShell cannot pass an empty value on.
                $acc = $env:CHARSIU_ACCURATE; if (-not $acc) { $acc = "$(Get-Ini 'npu' 'accurate')" }
                # A model without a table needs charsiu's 8-bit layers to make
                # sense at all, and a Qwen2 runs without the one it has
                # (charsiu_r76_notable).
                $name = if ($Model) { [IO.Path]::GetFileName($Model) } else { '' }
                $table = $Model -and (Test-Path -LiteralPath "$Model.aclip") -and $name -notmatch '^qwen2'
                $mix = if ($acc) { Test-Yes $acc } else { $Model -and (-not $table -or $NeedsAccurate -contains $name) }
                if (-not $mix) { Set-EnvDefault CHARSIU_NPU_INT8_LAYERS none }
            }
        } else {
            # ALL THREE CORES, as charsiu-runner sets on Linux. charsiu's own
            # default is one, and nothing here asked for more: until 2026-12-30
            # every `charsiu` on an RK3588 used a third of the NPU.
            Set-EnvDefault CHARSIU_NPU3588_CORES 3
            # A core of its own for each of charsiu's threads. Windows parks two
            # of the four fast cores at will and runs all of them on the other
            # two, at half the speed (compat_win.c).
            Set-EnvDefault CHARSIU_WIN_OWN_CORE 1
            # [npu] answer_on = cpu: the CPU computes the answer's layers and
            # the NPU the prompt and the output layer. The same sums, so the
            # same text. The NPU answers unless this says otherwise.
            $on = "$(Get-Ini 'npu' 'answer_on')".Trim().ToLowerInvariant()
            if ($on -eq 'cpu') {
                Set-EnvDefault CHARSIU_NPU3588_CPU_FRAC 1
                Say 'rk3588: the CPU writes the answer, because [npu] answer_on = cpu; the NPU reads the prompt'
            } elseif ($on -and $on -ne 'npu') { Warn "[npu] answer_on = ${on}: npu or cpu; the NPU answers" }
        }
        if ($is3588 -and -not ((Test-Path Env:CHARSIU_NPU3588_W4) -or (Test-Path Env:CHARSIU_NPU_W4V))) {
            # RK3588: 4-bit weights (W4A8) for a model with its step table
            # (MODEL.gguf.aclip), by charsiu's own rule. A model that came
            # without it, by hand or from an older charsiu, gets it here; the
            # tables are 1 to 15 MB. No table, or [npu] weights = int8: 8-bit
            # (w8a8). A caller that set either variable itself is left alone.
            $w = "$(Get-Ini 'npu' 'weights')".Trim().ToLowerInvariant()
            $by8 = $w -ne 'int4' -and $Model -and $Prefer8Bit -contains [IO.Path]::GetFileName($Model)
            if ($w -ne 'int8' -and -not $by8 -and $Model) { Get-RunTable $Model }
            if ($by8 -and $w -ne 'int8') {
                Set-EnvDefault CHARSIU_NPU_W4V 0
                Set-EnvDefault CHARSIU_NPU3588_W4 0
                Say 'rk3588: 8-bit weights, because this model answers better with them; [npu] weights = int4 is faster'
            } elseif ($w -eq 'int8') {
                Set-EnvDefault CHARSIU_NPU_W4V 0
                Set-EnvDefault CHARSIU_NPU3588_W4 0
                Say 'rk3588: 8-bit weights, because [npu] weights = int8'
            } elseif ($Model -and (Test-Path -LiteralPath "$Model.aclip")) {
                Say "rk3588: 4-bit weights if charsiu accepts $([IO.Path]::GetFileName($Model)).aclip for this model, else 8-bit"
            } else {
                Set-EnvDefault CHARSIU_NPU_W4V 0
                Set-EnvDefault CHARSIU_NPU3588_W4 0
                Say 'rk3588: 8-bit weights, which are slower: this model has no step table, and 4-bit weights without one give bad answers'
            }
        }
        # KMAX and GROUP MUST BE EQUAL (npudev.c gates int4 on it)
        Set-EnvDefault CHARSIU_NPU_KMAX $ks
        Set-EnvDefault CHARSIU_NPU_W4_GROUP $ks
        Set-EnvDefault CHARSIU_NPU_MAXN $mx
        Set-EnvDefault CHARSIU_COEF_ELEMS $co
        if (Test-Yes (Get-Ini 'npu' 'group_fit')) { Set-EnvDefault CHARSIU_NPU_W4_GROUP_FIT 1 }
    }
    $cpus = Get-Ini 'run' 'cpus'
    if ($cpus) { Set-EnvDefault CHARSIU_CPUS $cpus }
    $pool = Get-Ini 'run' 'pool_cpus'
    if ($pool) { Set-EnvDefault CHARSIU_POOL_CPUS $pool }
    if (Test-Yes (Get-Ini 'debug' 'enable')) { Set-EnvDefault CHARSIU_STAGES 1 }
    # [extra]: CHARSIU_NAME=VALUE lines, passed through
    if (Test-Path -LiteralPath $Conf) {
        $in = $false
        foreach ($l in [IO.File]::ReadAllLines($Conf)) {
            if ($l -match '^\s*\[(.*)\]\s*$') { $in = ($Matches[1].Trim() -eq 'extra'); continue }
            if (-not $in) { continue }
            $t = ($l -replace '\s+#.*$', '').Trim()
            if ($t -match '^(CHARSIU_[A-Za-z0-9_]+)=(.*)$') { Set-EnvDefault $Matches[1] $Matches[2] }
        }
    }
}

# The weight cache is on unless [run] cache says otherwise (on Linux it is
# off unless it says so; see config.ini).
function Use-Cache {
    $c = Get-Ini 'run' 'cache'
    if (-not $c) { return $true }
    return (Test-Yes $c)
}

# WHERE THE WEIGHT CACHE GOES. Beside the model (MODEL.gguf.wcache, what
# charsiu_run --cache writes) when one is already there or the model's folder
# takes a new file, so an existing cache keeps working. Otherwise, a model in a
# folder this user cannot write (an administrator's R:\npu, a read-only
# share, Program Files), %LOCALAPPDATA%\charsiu\cache\NAME-HASH.wcache: always
# this user's to write, and HASH (of the model's full path) keeps two models
# with one file name apart. Without this such a model was quantised again on
# every start, about 100 s on the TaishanPi.
function Test-DirWritable([string]$Dir) {
    $probe = Join-Path $Dir (".charsiu-write-test-$PID")
    try {
        [IO.File]::WriteAllText($probe, '')
        Remove-Item -LiteralPath $probe -Force -ErrorAction SilentlyContinue
        return $true
    } catch { return $false }
}

function Get-CacheHome {
    if ($env:CHARSIU_CACHE_HOME) { return $env:CHARSIU_CACHE_HOME }
    return (Join-Path $CharsiuHome 'cache')
}

function Get-UserCachePath([string]$Model) {
    $full = [IO.Path]::GetFullPath($Model).ToLowerInvariant()
    $sha = [Security.Cryptography.SHA256]::Create()
    $h = ($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($full)) | Select-Object -First 4 | ForEach-Object { $_.ToString('x2') }) -join ''
    return (Join-Path (Get-CacheHome) ("{0}-{1}.wcache" -f [IO.Path]::GetFileName($Model), $h))
}

# The runner arguments for the cache: --cache (beside the model) or
# --cache-at FILE.
function Get-CacheArgs([string]$Model) {
    $beside = "$Model.wcache"
    if (Test-Path -LiteralPath $beside) { return @('--cache') }
    $dir = Split-Path -Parent ([IO.Path]::GetFullPath($Model))
    if ($dir -and (Test-DirWritable $dir)) { return @('--cache') }
    $at = Get-UserCachePath $Model
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $at) | Out-Null
    return @('--cache-at', $at)
}

# ---- first run ---------------------------------------------------------------

function Initialize-Config {
    if (Test-Path -LiteralPath $Conf) { return }
    $t = Join-Path $Here 'config.ini'
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Conf) | Out-Null
    if (Test-Path -LiteralPath $t) { Copy-Item -LiteralPath $t -Destination $Conf }
    else { Set-Ini 'model' 'path' '' }
}

# ---- pull --------------------------------------------------------------------

function Get-FreeMB([string]$Dir) {
    try {
        $root = [IO.Path]::GetPathRoot((Resolve-Path -LiteralPath $Dir).Path)
        $di = New-Object IO.DriveInfo($root)
        return [int64]($di.AvailableFreeSpace / 1MB)
    } catch { return -1 }
}

function Get-HfSha256([string]$Repo, [string]$File) {
    try {
        $tree = Invoke-RestMethod -UseBasicParsing -TimeoutSec 30 -Uri "$HF/api/models/$Repo/tree/main"
        foreach ($e in $tree) {
            if ($e.path -eq $File -and $e.lfs -and $e.lfs.oid) { return [string]$e.lfs.oid }
        }
    } catch { }
    return ''
}

# SOURCES, as in charsiu-get. huggingface.co cannot be reached from mainland
# China, ModelScope can. With no choice made (auto) Hugging Face is asked first,
# and when it does not answer (no DNS, no connection, a reset; NOT a 404)
# ModelScope is used.
#
#   CHARSIU_MODEL_SOURCE=auto|huggingface|modelscope, or [pull] source in the
#   config. HF_ENDPOINT wins over both: that server and no other.
#
# These are the zoo files ModelScope has with the same size and sha256
# (compared with Hugging Face on 2026-12-24). One that is not in the list, or
# any other repository, is used from ModelScope only if the same repository
# there has the same file. The list is charsiu-get's (MIRRORS), kept in this
# file so that a package without it cannot be made; win/test/frontdoor.sh
# compares the two.
#
#   repo | file | bytes | sha256 | repo on ModelScope, when it has another name
$ModelScope = 'https://modelscope.cn'
$Mirrors = @'
bartowski/SmolLM2-135M-Instruct-GGUF|SmolLM2-135M-Instruct-Q4_0.gguf|91893088|bcc3af2849ad6095af57e9b5cd43775256efdc66e306acb529172f92d0c04b03
bartowski/SmolLM2-135M-Instruct-GGUF|SmolLM2-135M-Instruct-Q8_0.gguf|144811360|5a1395716f7913741cc51d98581b9b1228d80987a9f7d3664106742eb06bba83
bartowski/SmolLM2-360M-Instruct-GGUF|SmolLM2-360M-Instruct-Q4_0.gguf|229733280|c3608933eb6e5763b87f769bda40c204dc158333668c7af214644fe39da58627
bartowski/SmolLM2-1.7B-Instruct-GGUF|SmolLM2-1.7B-Instruct-Q4_0.gguf|993874912|99b866e77adee858930244229afa833dbe3372a7bf122905ea506119c6911ae8
TheBloke/TinyLlama-1.1B-Chat-v1.0-GGUF|tinyllama-1.1b-chat-v1.0.Q4_0.gguf|637699456|da3087fb14aede55fde6eb81a0e55e886810e43509ec82ecdc7aa5d62a03b556
bartowski/Llama-3.2-1B-Instruct-GGUF|Llama-3.2-1B-Instruct-Q4_0.gguf|773025920|fa0390e7c043f89ae1847bd6682d748041a99d4ef3de0e0b27d33b6af97a8be8
bartowski/Llama-3.2-1B-Instruct-GGUF|Llama-3.2-1B-Instruct-Q8_0.gguf|1321083008|432f310a77f4650a88d0fd59ecdd7cebed8d684bafea53cbff0473542964f0c3
unsloth/Llama-3.2-1B-Instruct-GGUF|Llama-3.2-1B-Instruct-Q4_1.gguf|831746080|a8bfc798acebfbadf78fb90f21ab5e6464f652dca08f32e188ef03c8b96003e9
bartowski/Llama-3.2-3B-Instruct-GGUF|Llama-3.2-3B-Instruct-Q4_0.gguf|1921909280|4d491003bf6b470e4d04233824c5c939b76d6c81974ba17a3ff207343e1d8e85
bartowski/Qwen2.5-1.5B-Instruct-GGUF|Qwen2.5-1.5B-Instruct-Q4_0.gguf|937535744|a5ab77ebbd1d6d70250ff415339935bebac619b7acc508f71545f08231369dc1
bartowski/Qwen2.5-Coder-1.5B-Instruct-GGUF|Qwen2.5-Coder-1.5B-Instruct-Q4_0.gguf|937535776|1165e56fbe4751906354a065e0d1d84e7db0352750929d6fe508fd0565f650a4
bartowski/Phi-3.5-mini-instruct-GGUF|Phi-3.5-mini-instruct-Q4_0.gguf|2182468896|6e0a4c93fe5db9408348cd2cbd15eee6f448efe6f91255a208c2d28701259b1d
unsloth/SmolLM3-3B-GGUF|SmolLM3-3B-Q4_0.gguf|1811456544|7077558daebcbb2b598aef526e420f82517d766084aff0e03950c56b86429622
ggml-org/Qwen3-0.6B-GGUF|Qwen3-0.6B-Q4_0.gguf|428970080|da2572f16c06133561ce56accaa822216f2391ef4d37fba427801cd6736417d4
ggml-org/Qwen3-0.6B-GGUF|Qwen3-0.6B-Q8_0.gguf|804753632|361cc68159042c36ebff7715dc5a2e4612153e88f3e9c9c234820849d6dc9e1d
unsloth/Qwen3-1.7B-GGUF|Qwen3-1.7B-Q4_0.gguf|1056782912|c876f159707a4e4f70e045106c69db15bfc935a4981706fd4f65c6e7ea1e81c5
unsloth/Qwen3-1.7B-GGUF|Qwen3-1.7B-Q8_0.gguf|1834426944|0becaa825564295d82e9af4d008bca5f8b7f5f73bf1c6a0b58f7c53ef26b47fd
unsloth/Qwen3-4B-Instruct-2507-GGUF|Qwen3-4B-Instruct-2507-Q4_0.gguf|2375773280|e0ba675d86ab277c61701c6793659b2ae801d95e3be791464c321e6fbf613be2
unsloth/gemma-3-270m-it-GGUF|gemma-3-270m-it-Q8_0.gguf|291546144|d156a5159f2f79c1b1d53c7c1cc20f1ff28ab8d00f17a292620aad13399b9698
unsloth/gemma-3-1b-it-GGUF|gemma-3-1b-it-Q4_0.gguf|721918496|27ee88e03be02e9ba73def9a819d570d8ad73716e50769e87f374ae394b0276e
unsloth/gemma-3-4b-it-GGUF|gemma-3-4b-it-Q4_0.gguf|2370065536|a3aa2db653fc95923d76e5d9039861d56f10dfb3c906afe6bcf8f72340ef2cbf
ggml-org/gemma-4-E2B-it-GGUF|gemma-4-E2B-it-Q4_0.gguf|2841481184|8e30dff3ac4c8434c49a7036fa15564bdbb6044e42bf04550bf1a096ad7e6a52
ggml-org/SmolVLM-256M-Instruct-GGUF|SmolVLM-256M-Instruct-Q8_0.gguf|175054528|2a31195d3769c0b0fd0a4906201666108834848db768af11de1d2cef7cd35e65
ggml-org/SmolVLM-256M-Instruct-GGUF|mmproj-SmolVLM-256M-Instruct-Q8_0.gguf|103769856|7e943f7c53f0382a6fc41b6ee0c2def63ba4fded9ab8ed039cc9e2ab905e0edd
ggml-org/SmolVLM-500M-Instruct-GGUF|SmolVLM-500M-Instruct-Q8_0.gguf|436806912|9d4612de6a42214499e301494a3ecc2be0abdd9de44e663bda63f1152fad1bf4
ggml-org/SmolVLM-500M-Instruct-GGUF|mmproj-SmolVLM-500M-Instruct-Q8_0.gguf|108783360|d1eb8b6b23979205fdf63703ed10f788131a3f812c7b1f72e0119d5d81295150
ggerganov/whisper.cpp|ggml-tiny.en.bin|77704715|921e4cf8686fdd993dcd081a5da5b6c365bfde1162e72b08d75ac75289920b1f|cjc1887415157/whisper.cpp
ggerganov/whisper.cpp|ggml-base.en.bin|147964211|a03779c86df3323075f5e796cb2ce5029f00ec8869eee3fdfb897afe36c6d002|cjc1887415157/whisper.cpp
'@

# The size the list's file has, 0 when it is not known.
function Get-ListedBytes([string]$Repo, [string]$File) {
    foreach ($l in $Mirrors -split "`r?`n") {
        $c = $l.Split('|')
        if ($c.Count -ge 4 -and $c[0] -eq $Repo -and $c[1] -ceq $File) { return [int64]$c[2] }
    }
    return [int64]0
}

function Get-SourceChoice {
    if ($env:HF_ENDPOINT) { return 'endpoint' }
    $s = $env:CHARSIU_MODEL_SOURCE
    if (-not $s) { $s = Get-Ini 'pull' 'source' }
    if (-not $s) { return 'auto' }
    if (@('auto', 'huggingface', 'modelscope') -notcontains $s) {
        Die "CHARSIU_MODEL_SOURCE (or [pull] source) is '$s'; it takes auto, huggingface or modelscope" 2
    }
    return $s.ToLowerInvariant()
}

# ModelScope's file list. Status: ok, absent (no such repository), down.
function Get-ModelScopeFiles([string]$Repo) {
    $r = Invoke-Captured (Need-Curl) @('-fsL', '--connect-timeout', '10', '--max-time', '60',
        "$ModelScope/api/v1/models/$Repo/repo/files?Revision=master")
    if ($r.Code -eq 22) { return [pscustomobject]@{ Status = 'absent'; Files = @() } }
    if ($r.Code -ne 0) { return [pscustomobject]@{ Status = 'down'; Files = @() } }
    try { $files = @((ConvertFrom-Json $r.Out).Data.Files | Where-Object { $_ }) }
    catch { return [pscustomobject]@{ Status = 'down'; Files = @() } }
    return [pscustomobject]@{ Status = 'ok'; Files = $files }
}

# Where ModelScope has a file: Status ok, absent or down. For a file in the
# list above the sha256 has to be the one listed there.
function Find-OnModelScope([string]$Repo, [string]$File) {
    $at = $Repo; $pin = ''
    foreach ($l in $Mirrors -split "`r?`n") {
        $c = $l.Split('|')
        if ($c.Count -ge 4 -and $c[0] -eq $Repo -and $c[1] -eq $File) {
            $pin = $c[3]
            if ($c.Count -ge 5) { $at = $c[4] }
        }
    }
    $r = [pscustomobject]@{ Status = ''; Name = 'ModelScope'; Url = "$ModelScope/models/$at/resolve/master/$File"; Size = [int64]0; Sha = '' }
    $list = Get-ModelScopeFiles $at
    $r.Status = $list.Status
    if ($r.Status -ne 'ok') { return $r }
    $f = $list.Files | Where-Object { $_.Path -ceq $File } | Select-Object -First 1
    if (-not $f -or -not $f.Sha256) { $r.Status = 'absent'; return $r }
    $r.Sha = ([string]$f.Sha256).ToLowerInvariant(); $r.Size = [int64]$f.Size
    if ($pin -and $r.Sha -ne $pin) {
        Warn "ModelScope's $File is not the file charsiu lists (sha256 $($r.Sha)); not used"
        $r.Status = 'absent'
    }
    return $r
}

function Stop-NoSource {
    Die "no model source can be reached: neither huggingface.co nor modelscope.cn answers.`n  Check the network and run the same command again. A model file you already`n  have works too: charsiu run FILE.gguf"
}

# Where a file of a Hugging Face repository is fetched from: Name, Url, and the
# Size and Sha it has there when they are known.
function Select-Source([string]$Url, [string]$Repo, [string]$File) {
    $face = [pscustomobject]@{ Status = 'ok'; Name = 'Hugging Face'; Url = $Url; Size = [int64]0; Sha = '' }
    $choice = Get-SourceChoice
    if ($choice -eq 'endpoint') { $face.Name = $HF }
    $why = ''
    if ($choice -eq 'auto') {
        # HEAD, to the end of the redirects: the files are on another host
        $h = Invoke-Captured (Need-Curl) @('-sIL', '--connect-timeout', '10', '--max-time', '30', $Url)
        if ($h.Code -ne 0) { $why = ', because Hugging Face does not answer' }
        elseif ($h.Out -match '(?im)^x-linked-etag:\s*"?([0-9a-f]{64})"?\s*$') { $face.Sha = $Matches[1] }
    }
    if ($choice -ne 'modelscope' -and -not $why) { Say "source: $($face.Name)"; return $face }
    $ms = Find-OnModelScope $Repo $File
    if ($ms.Status -eq 'down') {
        if ($why) { Stop-NoSource }
        Die 'modelscope.cn cannot be reached (CHARSIU_MODEL_SOURCE=auto tries Hugging Face too)'
    }
    if ($ms.Status -ne 'ok') { Die "ModelScope has no $Repo/$File that charsiu can use$why; there is no other source for this one" }
    Say "source: ModelScope (modelscope.cn)$why"
    return $ms
}

function Get-PartBytes([string]$Part) {
    if (Test-Path -LiteralPath $Part) { return [int64](Get-Item -LiteralPath $Part).Length }
    return [int64]0
}

# Resumable, and a connection that stops delivering does not hang it. curl's
# --retry fires on an error, and a transfer that hangs with the socket still
# open is not one, so a network blip left `charsiu pull` at the same
# megabyte for good. Each attempt gives up below CHARSIU_STALL_BPS (1024)
# bytes a second for CHARSIU_STALL_SECS (30) seconds, and the next one
# resumes with a range request (-C -). A stall (curl 28) and a dropped or
# refused connection (curl 56, 7, ...) are the same to it: it keeps going
# until no new byte has arrived for CHARSIU_GET_GIVEUP_SECS (300) seconds,
# waiting 1, 2, 4, ... seconds between attempts, at most
# CHARSIU_GET_BACKOFF_SECS (20). The give-up was 5 attempts in a row with
# nothing new, about a minute: a home network that drops out for longer
# ended the pull (CM5-IO, Windows 10, 2026-11-29).
#
# NOT curl --retry: it throws away what the failed attempt wrote and starts
# that attempt over. Only options curl 7.55 has: Windows 10 ships that one.
function Save-Url([string]$Url, [string]$Part, [int]$AtMost = 0) {
    $curl = Need-Curl
    $quiet = $env:CHARSIU_NO_PROGRESS -or [Console]::IsErrorRedirected
    $bps = 1024; if ($env:CHARSIU_STALL_BPS) { $bps = [int]$env:CHARSIU_STALL_BPS }
    $secs = 30; if ($env:CHARSIU_STALL_SECS) { $secs = [int]$env:CHARSIU_STALL_SECS }
    $giveup = 300; if ($env:CHARSIU_GET_GIVEUP_SECS) { $giveup = [int]$env:CHARSIU_GET_GIVEUP_SECS }
    if ($AtMost -gt 0) { $giveup = [math]::Min($giveup, $AtMost) }
    $cap = 20; if ($env:CHARSIU_GET_BACKOFF_SECS) { $cap = [int]$env:CHARSIU_GET_BACKOFF_SECS }
    $a = @('-fL', '--connect-timeout', '15', '--speed-limit', "$bps", '--speed-time', "$secs",
           '-C', '-', '-o', $Part)
    if ($quiet) { $a += '-sS' } else { $a += '--progress-bar' }
    $a += $Url
    # what a retry can mend: resolve, connect, partial file, timeout, TLS,
    # empty reply, send, receive, HTTP/2. A 404 (22) does not get better.
    $transient = @(5, 6, 7, 16, 18, 28, 35, 52, 55, 56, 92)
    $prev = Get-PartBytes $Part
    $dry = 0
    $try = 1
    # since a byte last arrived (or the pull started)
    $since = [Diagnostics.Stopwatch]::StartNew()
    while ($true) {
        $rc = Invoke-Here $curl $a
        if ($rc -eq 0 -or $transient -notcontains $rc) { return $rc }
        $now = Get-PartBytes $Part
        if ($now -gt $prev) { $dry = 0; $since.Restart() } else { $dry++ }
        $prev = $now
        $wait = [int][math]::Min($cap, [math]::Pow(2, [math]::Max(0, $dry - 1)))
        $idle = [int]$since.Elapsed.TotalSeconds
        if ($idle + $wait -ge $giveup) {
            Say "nothing new for $idle s (curl $rc): giving up"
            return $rc
        }
        $try++
        $why = if ($rc -eq 28) { 'connection stalled' } else { "connection dropped (curl $rc)" }
        Say "$why, resuming at $([int64][math]::Floor($now / 1MB)) MB in $wait s (attempt $try, nothing new for $idle s of $giveup)"
        Start-Sleep -Seconds $wait
    }
}

# Save-Url, and in auto mode a Hugging Face download that has brought nothing
# new for a minute goes on from ModelScope, where the part stopped. Only when
# both publish the same sha256: two different files would make one broken one.
# $Src then says ModelScope.
function Save-Model($Src, [string]$Part, [string]$Repo, [string]$File) {
    if ($Src.Name -ne 'Hugging Face' -or -not $Src.Sha -or (Get-SourceChoice) -ne 'auto') { return (Save-Url $Src.Url $Part) }
    $rc = Save-Url $Src.Url $Part 60
    # done, or something another server does not mend: a refusal, a full disk
    if (@(0, 22, 23) -contains $rc) { return $rc }
    $ms = Find-OnModelScope $Repo $File
    if ($ms.Status -eq 'ok' -and $ms.Sha -eq $Src.Sha) {
        Say 'source: ModelScope (modelscope.cn), because Hugging Face stopped sending'
        $Src.Name = $ms.Name; $Src.Url = $ms.Url
    }
    return (Save-Url $Src.Url $Part)
}

# The config names what was fetched when what it names is not here. A model
# somebody chose and still has is left alone (charsiu-get's claim_config).
function Set-ConfigModel([string]$Path) {
    Initialize-Config
    $cur = Get-CurrentModel
    if ($cur -and (Test-Path -LiteralPath $cur -PathType Leaf)) { return }
    Set-Ini 'model' 'path' $Path
    Say "config now runs $(Split-Path -Leaf $Path)"
}

function Invoke-Gate([string]$File) {
    $ck = Need-Exe 'charsiu_check'
    return (Invoke-Here $ck @($File))
}

function Get-Model([string]$Url, [string]$Base, [int]$WantMB, [string]$Repo) {
    New-Item -ItemType Directory -Force -Path $Models | Out-Null
    $out = Join-Path $Models $Base
    $part = "$out.part"
    $ck = Need-Exe 'charsiu_check'

    if (Test-Path -LiteralPath $out) {
        # Windows does not tell Qwen's qwen2.5-1.5b-instruct-q4_0.gguf from the
        # list's Qwen2.5-1.5B-Instruct-Q4_0.gguf, and they are different files
        $is = Get-Item -LiteralPath $out
        $size = Get-ListedBytes $Repo $Base
        if ($size -gt 0 -and $is.Length -ne $size) {
            $there = @(Get-ChildItem -LiteralPath $Models -File | Where-Object { $_.Name -eq $Base })[0].Name
            Die "$there in $Models has the name of $Base and is another file ($([int]($is.Length / 1MB)) MB, not $([int]($size / 1MB))).`n  To replace it: charsiu rm -f $there, then the same command again."
        }
        Say "already here: $out"
        $rc = (Invoke-Captured $ck @('-q', $out)).Code
        if ($rc -eq 0) { Set-ConfigModel $out; return }
        if ($rc -eq 3) { return }
        Warn '...but it does not pass the gate; fetching it again'
        Remove-Item -LiteralPath $out -Force
    }
    if ($WantMB -gt 0) {
        $free = Get-FreeMB $Models
        # the model, and the weight cache it will write beside itself
        $need = $WantMB + 128
        if ($free -ge 0 -and $free -lt $need) {
            Die "$Models has ${free} MB free and this needs about ${WantMB} MB (and its weight cache about as much again on the first run)"
        }
    }
    $src = [pscustomobject]@{ Name = ''; Url = $Url; Size = [int64]0; Sha = '' }
    if ($Repo) { $src = Select-Source $Url $Repo $Base }
    # a part as long as the file is the file; a server answers 416 to the rest of it
    if ($src.Size -gt 0 -and (Get-PartBytes $part) -gt $src.Size) { Remove-Item -LiteralPath $part -Force }
    if ($src.Size -gt 0 -and (Get-PartBytes $part) -eq $src.Size) {
        Say 'the whole file is already here; checking it'
        $rc = 0
    } else {
        Say "fetching $Base$(if ($WantMB) { ", about $WantMB MB" })"
        $rc = Save-Model $src $part $Repo $Base
    }
    if ($rc -ne 0) {
        $got = 0
        if (Test-Path -LiteralPath $part) { $got = [int]((Get-Item -LiteralPath $part).Length / 1MB) }
        Die "the download stopped after $got MB of about $WantMB MB (curl $rc).`n  It does not start over: the part that arrived is kept in`n    $part`n  and running the same command again picks up where it stopped."
    }
    if ($Repo) {
        $want = ''
        if ($src.Name -ne 'ModelScope') { $want = Get-HfSha256 $Repo $Base }
        if (-not $want) { $want = $src.Sha }
        if (-not $want) {
            Warn "could not read the published sha256 for $Base; the gate alone decides"
        } else {
            $got = (Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash.ToLowerInvariant()
            if ($got -ne $want.ToLowerInvariant()) {
                Remove-Item -LiteralPath $part -Force
                Die "sha256 of $Base is $got, and $($src.Name) publishes $want.`n  The download was deleted; running the same command again fetches it fresh."
            }
            Say "sha256 matches what $($src.Name) publishes ($($want.Substring(0, 12))...)"
        }
    } else {
        Say 'no published hash for a plain URL; the gate alone decides'
    }
    Say 'checking what actually came down'
    $rc = Invoke-Gate $part
    if ($rc -eq 0 -or $rc -eq 3) {
        Move-Item -LiteralPath $part -Destination $out -Force
        Say "kept $out"
        if ($rc -eq 0) { Set-ConfigModel $out }
        else { Say '  ...it is not a chat model, so the config still points at the one it did.' }
        return
    }
    Remove-Item -LiteralPath $part -Force
    Die "charsiu cannot run that file, so it was deleted rather than left in $Models"
}

# THE INT4 STEP TABLES, as charsiu-get's fetch_aclip. With MODEL.gguf.aclip
# beside a model charsiu chooses each row's int4 step by its error under
# calibration activations, and on the RK3588 it takes int4 weights (W4A8) at
# all only with the table. aclip.txt is charsiu's own list of the files a
# table is published for (scripts/charsiu-get, ACLIP_FILES), extracted when
# the package is built, as zoo.txt is. A table that does not come down is not
# an error: the model runs without it (int8 on the RK3588).
#
#   CHARSIU_ACLIP_URL   where the tables are (default: the charsiu release)
$AclipUrl = if ($env:CHARSIU_ACLIP_URL) { $env:CHARSIU_ACLIP_URL.TrimEnd('/') } else { 'https://github.com/gahingwoo/charsiu/releases/download/aclip-1' }

# The sha256 of each table of release aclip-1, so that a copy from anywhere
# is that table or is not used. CHARSIU_ACLIP_URL may name several places, with
# a space between them; they are tried in order.
$AclipSha = @'
gemma-3-1b-it-Q4_0.gguf.aclip|d65e0379ac72fdbd8fbc1291a8853ce89ebba6a667e8590b5994c7744d0092a2
gemma-3-270m-it-Q8_0.gguf.aclip|2b2eacb7443bcba2b705ff54812e43049c1ece5d33aa06bb1e7a655a32c83d60
gemma-3-4b-it-Q4_0.gguf.aclip|6858e603f12520c934ce633aa3cdf7c98b3848b025693b45fd7f9f915c7370c6
gemma-4-E2B-it-Q4_0.gguf.aclip|4bf3e7f0ae2256ddb0d88e4f133d794570a9e9c088098e3776b5d545a323573c
Llama-3.2-1B-Instruct-Q4_0.gguf.aclip|47cbe36f27b95d82fb74af75cbb2bd190f204497e90da78fdf68dc06f1b86509
Llama-3.2-1B-Instruct-Q4_1.gguf.aclip|782f2a88051a69bf1dbdb9bb330ef75dd03cc3d92a1b2b1ed91f800e7fe335aa
Llama-3.2-1B-Instruct-Q8_0.gguf.aclip|9e4bc5d7e0581609b3b27039f1604bad7d5221eff77ab9b8ce1f395b06b4a88e
Llama-3.2-3B-Instruct-Q4_0.gguf.aclip|c58d01a18075a2f8b38cb80e3ef18dcfa169d6f07e887b0dde8403a232a85312
Phi-3.5-mini-instruct-Q4_0.gguf.aclip|cdf3566e001b5cc3b24c2c233650f5625c3fb5bd07d1c65841b817375f2e9e0b
Qwen2.5-1.5B-Instruct-Q4_0.gguf.aclip|aeb56f45543bb70a1858e61f56f1f27bd5752f8d7571eb4d71615287bb23baa9
Qwen2.5-Coder-1.5B-Instruct-Q4_0.gguf.aclip|fa2dc74db0f57d0d1984161dbdd31a192659d5a26df17d1872d89b7be454075e
Qwen3-0.6B-Q4_0.gguf.aclip|e8b77ec430a4ef9b691d86f0a123f2d4be187909a17915dd069dce403879b353
Qwen3-0.6B-Q8_0.gguf.aclip|4b7ef7c9abcf109459ae4b971f2c05160811feee41e17ab58ca8d9fd7bedf0ee
Qwen3-1.7B-Q4_0.gguf.aclip|1e25b1648d22ebca497b1eab4d65109da3a18e59f939e45ce0e8b9e95135dcdb
Qwen3-1.7B-Q8_0.gguf.aclip|23787be0ef9cd08255ca787729f1e26761e3466bb936bea59652784af91a28a2
Qwen3-4B-Instruct-2507-Q4_0.gguf.aclip|8f1a95a0225ce969df89ca251f379dde14ecd71789b37febbf3f4d946b5bb26a
SmolLM2-1.7B-Instruct-Q4_0.gguf.aclip|80eb41c37a8b2d18d94ddfe47ab2041cf07943dde71a6adc5e6361be5485490f
SmolLM2-135M-Instruct-Q4_0.gguf.aclip|52a055ab73d91cda06cf5a12360390e9d916836f6dee9e903d69b640bd38296a
SmolLM2-135M-Instruct-Q8_0.gguf.aclip|fcdfcc6e26d99dc5befca693c52fd69e4bfdca24f453e658f79db5df9c9177c5
SmolLM2-360M-Instruct-Q4_0.gguf.aclip|bfd3b69590d5bb4d71a77bf15caa4405ce757c8b4e23188ec8fb84b7c225a8dc
SmolLM3-3B-Q4_0.gguf.aclip|094a40e829b918a837199a22cfefe23bf034fff009c00e06ba894c85c8b6d6e4
SmolVLM-256M-Instruct-Q8_0.gguf.aclip|3cb0de69ee6eb750f710d31755eacbdfbd159b3825f52468174fd3a1821d8ef9
SmolVLM-500M-Instruct-Q8_0.gguf.aclip|c30875b03b925f8641ade2229c76f0d559b8210404a3b52fd5108abf4198f798
tinyllama-1.1b-chat-v1.0.Q4_0.gguf.aclip|6fd58055155b48ea6d7a1c8b43678dad1d0fbd6102c1d4f8c5661cc896eb92f1
'@

function Get-AclipSha([string]$Base) {
    foreach ($l in $AclipSha -split "`r?`n") {
        $c = $l.Split('|')
        if ($c.Count -eq 2 -and $c[0] -eq "$Base.aclip") { return $c[1] }
    }
    return ''
}

function Test-Published([string]$Base) {
    $list = Join-Path $Here 'aclip.txt'
    if (-not (Test-Path -LiteralPath $list)) { return $false }
    $names = @([IO.File]::ReadAllLines($list) | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith('#') })
    # by case: qwen2.5-1.5b-instruct-q4_0.gguf (Qwen's own) and
    # Qwen2.5-1.5B-Instruct-Q4_0.gguf (the list's) are two files
    return ($names -ccontains $Base)
}

function Get-AclipDir { return (Join-Path $CharsiuHome 'aclip') }

# Before a run: the published table for a model that has none
# beside it and none of its own, wherever the model file came from.
function Get-RunTable([string]$Model) {
    $base = [IO.Path]::GetFileName($Model)
    if (Test-Path -LiteralPath "$Model.aclip") { return }
    if (@(Get-ChildItem -Path (Join-Path $env:CHARSIU_ACLIP_DIR '*') -Filter "$base.*.aclip" -File -ErrorAction SilentlyContinue).Count) { return }
    $dir = Split-Path -Parent ([IO.Path]::GetFullPath($Model))
    if (-not (Test-Published $base) -or -not (Test-DirWritable $dir)) { return }
    Get-Aclip $base $dir 60
}

function Get-Aclip([string]$Base, [string]$Dir = $Models, [int]$Seconds = 300) {
    if (-not (Test-Published $Base)) { return }
    $a = Join-Path $Dir "$Base.aclip"
    if (-not (Test-Path -LiteralPath (Join-Path $Dir $Base))) { return }
    if (Test-Path -LiteralPath $a) { return }
    $curl = Get-Curl
    if (-not $curl) { return }
    $part = "$a.part"
    $want = Get-AclipSha $Base
    $ok = $false
    $until = [DateTime]::UtcNow.AddSeconds($Seconds)
    foreach ($from in @("$AclipUrl".Split(' ') | Where-Object { $_ })) {
        for ($try = 1; $try -le 3 -and -not $ok; $try++) {
            $left = [int]($until - [DateTime]::UtcNow).TotalSeconds
            if ($left -lt 5) { break }
            $rc = (Invoke-Captured $curl @('-fsSL', '--connect-timeout', '10', '--speed-limit', '1024', '--speed-time', '15', '--max-time', "$left", '-o', $part, "$($from.TrimEnd('/'))/$Base.aclip")).Code
            if ($rc -eq 22) { break }                       # it answers, and has no such file
            if ($rc -ne 0 -or -not (Test-Path -LiteralPath $part)) { continue }
            $head = New-Object byte[] 8
            $fs = [IO.File]::OpenRead($part)
            try { $n = $fs.Read($head, 0, 8) } finally { $fs.Close() }
            $ok = ($n -eq 8 -and [Text.Encoding]::ASCII.GetString($head) -eq 'CSACLIP2')
            if ($ok -and $want -and (Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash.ToLowerInvariant() -ne $want) {
                Warn "$Base.aclip from $from is not the published step table (sha256); not used"
                $ok = $false; break
            }
        }
        if ($ok) { break }
    }
    if ($ok) {
        Move-Item -LiteralPath $part -Destination $a -Force
        Say "and its int4 step table: $a"
    } else {
        if (Test-Path -LiteralPath $part) { Remove-Item -LiteralPath $part -Force }
        Warn "no int4 step table came down for $Base; charsiu tries again when the model starts"
    }
}

function Show-Zoo {
    Write-Output ''
    Write-Output "Models verified to load on charsiu   (into $Models)"
    Write-Output ''
    Write-Output ('  {0,-22} {1,7}  {2}' -f 'NAME', 'SIZE', 'WHERE')
    foreach ($z in Get-Zoo) {
        $mb = $z.MB + $z.MmprojMB
        $have = ''
        if (Test-Path -LiteralPath (Join-Path $Models $z.File)) { $have = ' [have]' }
        Write-Output ('  {0,-22} {1,6}M  {2}{3}' -f $z.Name, $mb, $z.Repo, $have)
        if ($z.Note) { Write-Output ('  {0,-19} {1,7}  {2}' -f '', '', $z.Note) }
    }
    Write-Output ''
    Write-Output '  charsiu pull <name>              fetch one'
    Write-Output '  charsiu pull <user/repo> <file>  fetch a file from any repo'
    Write-Output '  charsiu pull --check FILE        gate a file you already have'
    Write-Output ''
}

function Invoke-Pull([string[]]$A) {
    if ($A.Count -eq 0 -or $A[0] -eq '--list' -or $A[0] -eq 'list') { Show-Zoo; return }
    switch ($A[0]) {
        '--zoo' {
            # the zoo as data, for the desktop app; the same records as
            # charsiu-get --zoo on Linux
            Write-Output "dir|$Models"
            $cur = Get-CurrentModel
            if ($cur) { Write-Output "current|$cur" }
            foreach ($z in Get-Zoo) {
                Write-Output ("zoo|{0}|{1}|{2}|{3}|{4}|{5}|{6}" -f $z.Name, $z.Repo, $z.File, $z.MB, $z.Note, $z.Mmproj, $(if ($z.MmprojMB) { $z.MmprojMB } else { '' }))
            }
            return
        }
        '--wizard' { Invoke-Setup; return }
        '--check' {
            if ($A.Count -lt 2) { Die '--check needs a file' 2 }
            exit (Invoke-Gate $A[1])
        }
    }
    $arg = $A[0]
    $z = Get-Zoo | Where-Object { $_.Name -eq $arg } | Select-Object -First 1
    if ($z) {
        Get-Model "$HF/$($z.Repo)/resolve/main/$($z.File)" $z.File $z.MB $z.Repo
        Get-Aclip $z.File
        if ($z.Mmproj) {
            Write-Output ''
            Write-Output '  and its vision tower, which is the other half of this model:'
            Get-Model "$HF/$($z.Repo)/resolve/main/$($z.Mmproj)" $z.Mmproj $z.MmprojMB $z.Repo
            Write-Output '  Both halves are here. To ask it about a picture:'
            Write-Output '    charsiu --image photo.jpg "what is in this picture?"'
        }
        return
    }
    if ($arg -match '^https?://') { Get-Model $arg ([IO.Path]::GetFileName(([Uri]$arg).AbsolutePath)) 0 ''; return }
    if ($arg -match '^[^/\\]+/[^/\\]+$') {
        if ($A.Count -ge 2) { Get-Model "$HF/$arg/resolve/main/$($A[1])" $A[1] 0 $arg; Get-Aclip $A[1]; return }
        Say "listing $arg"
        $choice = Get-SourceChoice
        $ms = ($choice -eq 'modelscope')
        if (-not $ms) {
            try {
                $tree = Invoke-RestMethod -UseBasicParsing -TimeoutSec 30 -Uri "$HF/api/models/$arg/tree/main"
                $tree | Where-Object { $_.path -like '*.gguf' } | ForEach-Object { Write-Output "  $($_.path)" }
            } catch {
                # an answer, such as a 404, is an answer; ModelScope is for none
                if ($choice -ne 'auto' -or $_.Exception.Response) { Die "could not list $arg ($($_.Exception.Message))" }
                $ms = $true
            }
        }
        if ($ms) {
            $list = Get-ModelScopeFiles $arg
            if ($list.Status -eq 'down') { if ($choice -eq 'auto') { Stop-NoSource } else { Die 'modelscope.cn cannot be reached' } }
            if ($list.Status -ne 'ok') { Die "ModelScope has no repo $arg" }
            Say 'source: ModelScope (modelscope.cn)'
            $list.Files | Where-Object { $_.Path -like '*.gguf' } | ForEach-Object { Write-Output "  $($_.Path)" }
        }
        Write-Output ''
        Write-Output "  charsiu pull $arg <file>   downloads, checks, and keeps it only if it runs."
        return
    }
    Die "no zoo entry called '$arg'. Run charsiu pull with no arguments for the list."
}

# ---- setup -------------------------------------------------------------------

function Invoke-Setup {
    Initialize-Config
    $zoo = @(Get-Zoo | Where-Object { $_.File -like '*.gguf' -and $_.Name -notlike 'clip-*' })
    Write-Output ''
    Write-Output 'charsiu: which model?'
    Write-Output ''
    Write-Output '  charsiu re-quantises whatever it loads, so a smaller file is a faster first'
    Write-Output '  run rather than a worse one. The 1B Llama is what the board measurements use.'
    Write-Output ''
    for ($i = 0; $i -lt $zoo.Count; $i++) {
        $z = $zoo[$i]
        $have = ''
        if (Test-Path -LiteralPath (Join-Path $Models $z.File)) { $have = '  (already here)' }
        Write-Output ('  {0,2}  {1,-22} {2,6}M  {3}{4}' -f ($i + 1), $z.Name, ($z.MB + $z.MmprojMB), $z.Note, $have)
    }
    Write-Output ''
    $sel = Read-Host 'Number or name (Enter to decide later)'
    if (-not $sel) { Write-Output '  later, then: charsiu pull lists them all.'; return }
    $pick = $null
    $n = 0
    if ([int]::TryParse($sel, [ref]$n) -and $n -ge 1 -and $n -le $zoo.Count) { $pick = $zoo[$n - 1] }
    else { $pick = $zoo | Where-Object { $_.Name -eq $sel } | Select-Object -First 1 }
    if (-not $pick) { Die "no model called '$sel'" 2 }
    Invoke-Pull @($pick.Name)
}

# ---- run / chat --------------------------------------------------------------

# The flags of charsiu_run that take a value, which the bare-word scan steps
# over (the Linux runner's list).
$ValueFlags = @('--sys', '-n', '-c', '-t', '--temp', '--top-p', '--seed', '--hold-secs', '--cache-at', '--image', '--mmproj')

function Invoke-Run([string]$Named, [string[]]$A, [switch]$Bench) {
    $show = $false
    $rest = New-Object System.Collections.Generic.List[string]
    foreach ($x in $A) { if ($x -eq '--show') { $show = $true } else { $rest.Add($x) } }
    $A = $rest.ToArray()

    # A BARE WORD IS THE QUESTION (the runner's rule, word for word): it
    # becomes -p with the chat template and -q, and flags keep their values.
    $hasP = $false; $bare = $false; $skip = $false
    foreach ($x in $A) {
        if ($skip) { $skip = $false; continue }
        if ($x -eq '-p' -or $x -eq '-f') { $hasP = $true; $skip = $true }
        elseif ($ValueFlags -contains $x) { $skip = $true }
        elseif ($x.StartsWith('-')) { }
        else { $bare = $true }
    }
    if ($bare -and -not $hasP) {
        $out = New-Object System.Collections.Generic.List[string]
        $q = $null; $skip = $false
        foreach ($x in $A) {
            if ($skip) { $out.Add($x); $skip = $false; continue }
            if ($ValueFlags -contains $x) { $out.Add($x); $skip = $true }
            elseif ($x.StartsWith('-')) { $out.Add($x) }
            elseif ($null -eq $q) { $q = $x }
            else { $out.Add($x) }
        }
        $out.Add('-p'); $out.Add($q)
        if ($q -match '^[A-Za-z0-9_-]+$') {
            [Console]::Error.WriteLine("${Self}: reading `"$q`" as a question, not a command. ``charsiu --help`` lists the commands.")
        }
        if (-not ($out -contains '--chat' -or $out -contains '-i' -or $out -contains '--interactive')) { $out.Add('--chat') }
        if (-not ($out -contains '-q')) { $out.Add('-q') }
        $A = $out.ToArray()
    }
    $ask = ($A -contains '--info') -or ($A -contains '--tokens') -or ($A -contains '--logits')
    $interactive = (-not $bare) -and (-not $hasP) -and (-not $ask) -and (-not $Bench) -and (-not $show)

    $model = Select-Model $Named -Quiet:$show
    $run = Need-Exe 'charsiu_run'
    $threads = Get-Ini 'run' 'threads'; if (-not $threads) { $threads = '4' }
    $ctx = Get-Ini 'run' 'context'; if (-not $ctx) { $ctx = '512' }
    Set-RunEnvironment $model

    $argv = New-Object System.Collections.Generic.List[string]
    $argv.Add($model)
    $argv.Add('-c'); $argv.Add($ctx)
    $argv.Add('-t'); $argv.Add($threads)
    if ((Use-Cache) -and -not ($A -contains '--cache' -or $A -contains '--cache-at')) { $argv.AddRange([string[]](Get-CacheArgs $model)) }

    if ($Bench) {
        Write-Output ''
        Write-Output "  charsiu bench: $(Split-Path -Leaf $model)"
        $mode = 'CPU'; if ($env:CHARSIU_NPU -eq '1') { $mode = $(if ($env:CHARSIU_NPU_W4V -eq '0') { 'NPU, 8-bit weights' } else { 'NPU, 4-bit weights where the model has a step table' }) }
        Write-Output "  $mode, $threads threads, context $ctx"
        Write-Output ''
        Write-NpuHint
        $argv.AddRange([string[]]@('-p', 'The capital of France is', '-n', '64', '--ignore-eos', '-q'))
        $r = Invoke-Captured $run $argv.ToArray()
        $all = $r.Out + "`n" + $r.Err
        $m = [regex]::Match($all, 'gen 64 tok in [0-9]+ ms, [0-9.]+ tok/s')
        if ($m.Success) { Write-Output "  $($m.Value)" } else { Write-Output '  (no rate reported)'; [Console]::Error.WriteLine($r.Err) }
        $m = [regex]::Match($all, '[0-9.]+ GB/s of weights')
        if ($m.Success) { Write-Output "  $($m.Value)" }
        Write-Output ''
        exit $r.Code
    }

    if ($interactive) { $argv.Add('-i') }
    if ($A.Count) { $argv.AddRange([string[]]$A) }
    if ($show) {
        $envs = Get-ChildItem Env: | Where-Object { ($_.Name -like 'CHARSIU_*' -or $_.Name -eq 'XDG_CACHE_HOME') -and $script:Inherited -notcontains $_.Name } |
                ForEach-Object { "$($_.Name)=$($_.Value)" }
        Write-Output ("env " + ($envs -join ' ') + " ``")
        Write-Output ("  " + (Quote-Arg $run) + ' ' + (($argv | ForEach-Object { Quote-Arg $_ }) -join ' '))
        if ($script:Inherited.Count) { Write-Output "# from the environment, not the config: $($script:Inherited -join ' ')" }
        exit 0
    }
    Write-NpuHint
    exit (Invoke-Here $run $argv.ToArray())
}

# ---- serve -------------------------------------------------------------------

function Invoke-Serve([string[]]$A) {
    $model = ''
    if ($env:CHARSIU_MODEL) { $model = $env:CHARSIU_MODEL }
    $model = Select-Model $model
    $bin = Need-Exe 'charsiu_serve'
    # Only a context somebody chose is passed on: charsiu_serve lowers its own
    # default of 2048 when the model would not fit on the NPU beside it, and
    # keeps one it is given. 2048 is what config.ini had written out until
    # 2026-12, in every user's copy, so that value is nobody's choice; nor is
    # [run]'s 512. The ready line says the context that came out.
    $ctx = Get-Ini 'serve' 'context'
    if (-not $ctx) { $ctx = Get-Ini 'run' 'context'; if ($ctx -eq '512') { $ctx = '' } }
    if ($ctx -eq '2048') { $ctx = '' }
    $threads = Get-Ini 'run' 'threads'; if (-not $threads) { $threads = '4' }
    Set-RunEnvironment $model
    $argv = New-Object System.Collections.Generic.List[string]
    $argv.Add($model)
    if ($ctx) { $argv.AddRange([string[]]@('-c', $ctx)) }
    $argv.AddRange([string[]]@('-t', $threads))
    # charsiu 0.3's charsiu_serve has no weight cache (--cache is charsiu_run's)
    # and wants a real port: --port 0 asks the system for a free one here
    $port = '11434'; $hostA = ''
    for ($i = 0; $i -lt $A.Count; $i++) {
        if ($A[$i] -eq '--cache') { continue }
        if ($A[$i] -eq '--cache-at') { $i++; continue }
        if ($A[$i] -eq '--port' -and $i + 1 -lt $A.Count) {
            $port = $A[$i + 1]
            if ($port -eq '0') {
                $l = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
                $l.Start(); $port = [string]$l.LocalEndpoint.Port; $l.Stop()
            }
            $argv.AddRange([string[]]@('--port', $port)); $i++; continue
        }
        if ($A[$i] -eq '--host' -and $i + 1 -lt $A.Count) { $hostA = $A[$i + 1] }
        $argv.Add($A[$i])
    }
    # this machine only unless told otherwise (charsiu_serve.exe's own default)
    if (-not $hostA) { $hostA = '127.0.0.1'; $argv.AddRange([string[]]@('--host', $hostA)) }
    if ($port -ne '0') {
        $shown = $hostA; if ($hostA -eq '0.0.0.0') { $shown = '127.0.0.1' }
        [Console]::Error.WriteLine('')
        [Console]::Error.WriteLine("  OpenAI     http://${shown}:$port/v1/chat/completions")
        [Console]::Error.WriteLine("  Anthropic  http://${shown}:$port/v1/messages")
        if ($hostA -eq '127.0.0.1') { [Console]::Error.WriteLine('  (this machine only; --host 0.0.0.0 offers it to the network)') }
    }
    Write-NpuHint
    exit (Invoke-Here $bin $argv.ToArray())
}

# ---- list / rm / show / ps ---------------------------------------------------

function Invoke-List {
    $cur = Get-CurrentModel
    $ck = Find-Exe 'charsiu_check'
    Write-Output ('{0,-44} {1,8}  {2,-5} {3}' -f 'NAME', 'SIZE', 'RUNS', 'WHERE')
    $all = Get-AllModels
    foreach ($f in $all) {
        $it = Get-Item -LiteralPath $f
        $runs = '?'
        if ($ck) { if ((Invoke-Captured $ck @('-q', $f)).Code -eq 0) { $runs = 'yes' } else { $runs = 'NO' } }
        $mark = ''; if ($f -eq $cur) { $mark = ' *' }
        Write-Output ('{0,-44} {1,7}M  {2,-5} {3}{4}' -f $it.Name, [int]($it.Length / 1MB), $runs, $it.DirectoryName, $mark)
    }
    if ($all.Count -eq 0) { Write-Output ''; Write-Output '  nothing yet. `charsiu pull` fetches one.' }
}

function Invoke-Rm([string[]]$A) {
    $force = $false
    $names = @()
    foreach ($x in $A) { if ($x -eq '-f') { $force = $true } else { $names += $x } }
    if ($names.Count -eq 0) { Die 'charsiu rm: which model? (charsiu list)' 2 }
    $cur = Get-CurrentModel
    $rc = 0
    foreach ($n in $names) {
        $t = Resolve-Model $n
        if (-not $t) { [Console]::Error.WriteLine("charsiu rm: no such model: $n"); $rc = 1; continue }
        if ($t -eq $cur -and -not $force) {
            [Console]::Error.WriteLine("charsiu rm: $n is the model in use. -f to remove it anyway."); $rc = 1; continue
        }
        Remove-Item -LiteralPath $t -Force
        Write-Output "removed $t"
        # the weight cache, beside the model or in the user's folder; on the
        # RK3576 the packed weights are a second file, .pk, of the same size
        $uc = Get-UserCachePath $t
        foreach ($own in @("$t.wcache", "$t.wcache.pk", $uc, "$uc.pk")) {
            if (Test-Path -LiteralPath $own) { Remove-Item -LiteralPath $own -Force; Write-Output "removed $own" }
        }
        # its int4 step table (charsiu pull) belongs to that file and no other
        if (Test-Path -LiteralPath "$t.aclip") { Remove-Item -LiteralPath "$t.aclip" -Force; Write-Output "removed $t.aclip" }
        foreach ($own in @(Get-ChildItem -Path (Join-Path (Get-AclipDir) '*') -Filter "$([IO.Path]::GetFileName($t)).*.aclip" -File -ErrorAction SilentlyContinue)) {
            Remove-Item -LiteralPath $own.FullName -Force; Write-Output "removed $($own.FullName)"
        }
    }
    exit $rc
}

function Invoke-Show([string[]]$A) {
    $n = ''; if ($A.Count) { $n = $A[0] } else { $n = Get-CurrentModel }
    if (-not $n) { Die 'charsiu show: no model set and none named' 2 }
    $m = Resolve-Model $n
    if (-not $m) { Die "charsiu show: no such model: $n" 2 }
    $run = Find-Exe 'charsiu_run'
    if ($run) { Write-Output (Invoke-Captured $run @($m, '--info')).Out }
    $ck = Find-Exe 'charsiu_check'
    if ($ck) { exit (Invoke-Here $ck @($m)) }
}

function Get-NpuCounters {
    try {
        $s = Get-Counter -Counter @('\RK3576 NPU(*)\% Busy Time', '\RK3576 NPU(*)\Jobs/sec', '\RK3576 NPU Memory\Buffer Bytes') -ErrorAction Stop
        return $s.CounterSamples
    } catch { }
    # rknpumcdm: its cores are GPU engines ("..._engtype_rk3588 npu core 0")
    try {
        $s = (Get-Counter -Counter '\GPU Engine(*engtype_*npu*)\Utilization Percentage' -ErrorAction Stop).CounterSamples
        if ($s) { return $s }
    } catch { }
    return $null
}

function Invoke-Ps {
    Write-Output ('{0,-8} {1,-14} {2}' -f 'PID', 'NAME', 'MEMORY')
    $p = @(Get-Process -Name 'charsiu_run', 'charsiu_serve' -ErrorAction SilentlyContinue)
    foreach ($x in $p) { Write-Output ('{0,-8} {1,-14} {2} MB' -f $x.Id, $x.ProcessName, [int]($x.WorkingSet64 / 1MB)) }
    if ($p.Count -eq 0) { Write-Output '(nothing running)' }
    Write-Output ''
    $d = Get-NpuDevice -WithDriver
    if (-not $d.Present) { Write-Output '  npu              not present (firmware setup: NPU (experimental))' }
    elseif ($d.Started) { Write-Output "  npu              started   $($d.Driver)" }
    else { Write-Output "  npu              problem $($d.Problem)" }
    $c = Get-NpuCounters
    if ($c) {
        foreach ($s in $c) {
            $name = ($s.Path -split '\\')[-1]
            $inst = $s.InstanceName
            Write-Output ('  {0,-16} {1,-28} {2:N1}' -f $inst, $name, $s.CookedValue)
        }
    } elseif ($d.Started) {
        Write-Output '  counters         not registered (tools\rknpu-perfcounters.ps1 registers them)'
    }
}

# ---- doctor ------------------------------------------------------------------

function Invoke-Doctor {
    $bad = 0
    function Row($ok, $what, $how) {
        $w = 'ok  '; if ($ok -eq $false) { $w = 'FAIL'; $script:docBad++ } elseif ($ok -eq $null) { $w = 'note' }
        Write-Output ('  {0}  {1,-14} {2}' -f $w, $what, $how)
    }
    $script:docBad = 0
    Write-Output ''
    Write-Output "  charsiu $Version on Windows"
    Write-Output ''
    $os = [Environment]::OSVersion.Version
    $arch = $env:PROCESSOR_ARCHITECTURE
    # Windows 10 on Arm runs this in the x86 powershell.exe: the machine is
    # PROCESSOR_ARCHITEW6432 there (charsiu-install.ps1 does the same)
    if ($env:PROCESSOR_ARCHITEW6432) { $arch = $env:PROCESSOR_ARCHITEW6432 }
    Row ($arch -eq 'ARM64') 'machine' "$arch, Windows $($os.Major).$($os.Minor).$($os.Build)"
    $d = Get-NpuDevice -WithDriver
    if (-not $d.Present) { Row $false 'npu device' 'ACPI\RKCP3576 / RKCP3588 is not there: enable "NPU (experimental)" in the firmware setup' }
    elseif (-not $d.Started) { Row $false 'npu driver' "problem code $($d.Problem): charsiu-install.ps1 -Driver stages rknpu.sys (then restart)" }
    else { Row $true 'npu driver' "started, $($d.Driver)" }
    if ($d.Started) {
        if ($d.Mcdm) { Row $true 'npu access' 'rknpumcdm (MCDM): every user may open it' }
        elseif (Test-Admin) { Row $true 'npu access' 'this is an administrator session' }
        elseif ($d.UserAccess) { Row $true 'npu access' 'UserAccess = 1: this user may open the NPU' }
        else { Row $false 'npu access' 'administrators only: run charsiu-install.ps1 once from an administrator PowerShell and restart, or use an administrator terminal' }
        if (-not $d.Iommu) { Row $null 'npu iommu' 'M6Iommu = 0 (bypass): the NPU stays administrators only' }
        if ($d.Sddl) { Row $null 'npu security' "$($d.Sddl)" } else { Row $null 'npu security' 'no device Security value (the class decides; an older rknpu.inf)' }
        if (Get-NpuCounters) { Row $true 'counters' 'NPU performance counters (rknpu, or the MCDM engines) are there' }
        else { Row $null 'counters' 'not registered; tools\rknpu-perfcounters.ps1 registers them (charsiu ps, the desktop app)' }
    }
    foreach ($e in 'charsiu_run', 'charsiu_serve', 'charsiu_check', 'charsiu_calibrate') {
        $p = Find-Exe $e
        if (-not $p) { Row $false $e 'missing'; continue }
        $v = (Invoke-Captured $p @('--version')).Out.Trim()
        Row $true $e "$v"
    }
    if (Test-Path -LiteralPath $Conf) { Row $true 'config' $Conf } else { Row $null 'config' "$Conf (not yet; charsiu setup writes it)" }
    $m = Get-CurrentModel
    $all = Get-AllModels
    if ($m -and (Test-Path -LiteralPath $m)) { Row $true 'model' $m }
    elseif ($all.Count) { Row $null 'model' "the config names none; $($all.Count) here, charsiu uses the only one or asks" }
    else { Row $false 'model' 'none here: charsiu pull' }
    if (Test-Path -LiteralPath $Models) {
        $free = Get-FreeMB $Models
        Row ($free -lt 0 -or $free -gt 1024) 'disk' "$free MB free where the models are ($Models)"
    }
    $curl = Get-Curl
    Row ([bool]$curl) 'curl' $(if ($curl) { $curl } else { 'missing: charsiu pull needs it' })
    Write-Output ''
    if ($script:docBad) { exit 1 }
}

# ---- update ------------------------------------------------------------------

function Invoke-Update([string[]]$A) {
    $inst = Join-Path $Here 'charsiu-install.ps1'
    if (-not (Test-Path -LiteralPath $inst)) { Die "charsiu-install.ps1 is not beside this script ($Here)" }
    $ps = Join-Path $PSHOME 'powershell.exe'
    if (-not (Test-Path -LiteralPath $ps)) { $ps = (Get-Process -Id $PID).Path }
    $argv = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $inst, '-Update') + $A
    exit (Invoke-Here $ps $argv)
}

function Show-Usage {
@"
charsiu $Version, an open LLM runtime for the RK3576 NPU, on Windows on Arm

  charsiu                       a conversation, or the guided setup on a new machine
  charsiu "what is a bandgap"   ask once and exit
  charsiu -p "..."              print mode (a completion, no chat template)
  charsiu --image FILE "..."    ask about a picture, with a model that sees

  charsiu run MODEL [PROMPT]    use a particular model
  charsiu pull [NAME]           fetch one; no NAME lists them
  charsiu list                  what is here                        (alias: ls)
  charsiu rm [-f] NAME          delete one, and its weight cache
  charsiu show [MODEL]          what it is, and whether it can run here
  charsiu ps                    is anything running, and what the NPU is doing
  charsiu bench                 tokens per second on this board
  charsiu doctor                what works and what does not
  charsiu serve [--port N]      an OpenAI and Anthropic compatible endpoint,
                                on 127.0.0.1:11434 (--host 0.0.0.0 for the network)
  charsiu update                fetch the latest release and reinstall
  charsiu setup                 the guided screen, on purpose

  models  $Models
  config  $Conf
"@
}

# ---- the front door ----------------------------------------------------------

$A = @($args | ForEach-Object { [string]$_ })
$cmd = ''
if ($A.Count) { $cmd = $A[0] }
$rest = @()
if ($A.Count -gt 1) { $rest = $A[1..($A.Count - 1)] }

switch -CaseSensitive ($cmd) {
    { $_ -in '-h', '--help', 'help' } { Show-Usage; exit 0 }
    { $_ -in '-V', '--version' } { Write-Output "charsiu $Version"; exit 0 }
    'setup' { Invoke-Setup; exit 0 }
    'update' { Invoke-Update $rest }
    'doctor' { Invoke-Doctor; exit 0 }
    'pull' { Invoke-Pull $rest; exit 0 }
    { $_ -in 'list', 'ls' } { Invoke-List; exit 0 }
    'rm' { Invoke-Rm $rest }
    'show' { Invoke-Show $rest; exit 0 }
    'ps' { Invoke-Ps; exit 0 }
    'bench' { Invoke-Run '' $rest -Bench }
    'serve' { Invoke-Serve $rest }
    'run' {
        if ($rest.Count -lt 1) { Die 'charsiu run: which model?' 2 }
        $more = @(); if ($rest.Count -gt 1) { $more = $rest[1..($rest.Count - 1)] }
        Invoke-Run $rest[0] $more
    }
}

# No subcommand: a conversation, or the guided screen on a machine with
# nothing set up yet (the Linux front door's one rule).
$cfgModel = Get-CurrentModel
if ($A.Count -eq 0 -and -not ($cfgModel -and (Test-Path -LiteralPath $cfgModel)) -and (Get-AllModels).Count -eq 0) {
    Invoke-Setup
    if ((Get-AllModels).Count -eq 0) { exit 0 }
}
Invoke-Run '' $A
