# the plan for each model, context and free memory; the process is ended as soon as it has said its plan
$ErrorActionPreference='Stop'; $exe=(Resolve-Path pkg\charsiu_run.exe).Path
$hf='https://huggingface.co'; $ac='https://github.com/gahingwoo/charsiu/releases/download/aclip-1'
$models=@(
 'ggml-org/Qwen3-0.6B-GGUF/Qwen3-0.6B-Q8_0.gguf','ggml-org/Qwen3-0.6B-GGUF/Qwen3-0.6B-Q4_0.gguf',
 'bartowski/Llama-3.2-1B-Instruct-GGUF/Llama-3.2-1B-Instruct-Q8_0.gguf','bartowski/Llama-3.2-1B-Instruct-GGUF/Llama-3.2-1B-Instruct-Q4_0.gguf',
 'unsloth/gemma-3-1b-it-GGUF/gemma-3-1b-it-Q4_0.gguf','bartowski/Qwen2.5-1.5B-Instruct-GGUF/Qwen2.5-1.5B-Instruct-Q4_0.gguf',
 'unsloth/Qwen3-1.7B-GGUF/Qwen3-1.7B-Q4_0.gguf','unsloth/Qwen3-1.7B-GGUF/Qwen3-1.7B-Q8_0.gguf','bartowski/SmolLM2-1.7B-Instruct-GGUF/SmolLM2-1.7B-Instruct-Q4_0.gguf')
$e=@{CHARSIU_SOC='rk3576';CHARSIU_NPU='1';CHARSIU_NPU_QUANT='1';CHARSIU_NPU_W4V='1';CHARSIU_NPU_KMAX='1024';CHARSIU_NPU_W4_GROUP='1024';CHARSIU_NPU_MAXN='262144';CHARSIU_COEF_ELEMS='65536';CHARSIU_ACLIP_SELFCAL='0';CHARSIU_NO_WCACHE='1';CHARSIU_MEM_VERBOSE='1'}
foreach($k in $e.Keys){ Set-Item "Env:$k" $e[$k] }
foreach($p in $models){ $i=$p.LastIndexOf('/'); $repo=$p.Substring(0,$i); $f=$p.Substring($i+1)
  curl.exe -fsSL --retry 3 -o $f "$hf/$repo/resolve/main/$f"; curl.exe -fsSL --retry 3 -o "$f.aclip" "$ac/$f.aclip"
  $avs = if($f -eq 'Qwen3-0.6B-Q8_0.gguf'){1024,1229,1382,1536,2048}else{1382,1536,2048}
  # 'run': charsiu_run with no -c; 'serve': charsiu_serve with no -c
  foreach($c in '512','1024','2048','4096','run','serve'){ foreach($a in $avs){ $env:CHARSIU_MEM_AVAIL_MB="$a"; Remove-Item err.txt -EA 0
    if($c -eq 'serve'){ $x=$exe.Replace('_run','_serve'); $ar="$f --host 127.0.0.1 --port 1${a}" } elseif($c -eq 'run'){ $x=$exe; $ar="$f -n 1 -p hi" } else { $x=$exe; $ar="$f -c $c -n 1 -p hi" }
    $q=Start-Process $x -ArgumentList $ar -PassThru -NoNewWindow -RedirectStandardError err.txt -RedirectStandardOutput out.txt; $null=$q.Handle
    $l=''; for($t=0;$t -lt 600;$t++){ Start-Sleep -Milliseconds 100; $l=(Get-Content err.txt -EA 0 | ? {$_ -match 'memory plan (\w+):'} | select -First 1); if($l -or $q.HasExited){break} }
    if(-not $q.HasExited){ Stop-Process -Id $q.Id -Force; $q.WaitForExit() }
    $g=''; $m2=(Get-Content err.txt -EA 0 | ? {$_ -match 'context (\d+) instead of'} | select -First 1); if($m2 -match 'context (\d+) instead of'){ $g="->$($Matches[1])" }; if(Get-Content err.txt -EA 0 | ? {$_ -match 'neither the NPU nor the CPU'}){ $g+=' tight' }
    if($l -match 'memory plan (\w+): device (\d+).*fixed (\d+) MB.*need (\d+) MB \(full (\d+), cpu (\d+)\); (\d+) of (\d+)'){ "ROW $f|$c$g|$a|$($Matches[1])|$($Matches[7])/$($Matches[8])|full $($Matches[5])|cpu $($Matches[6])|fixed $($Matches[3])|dev $($Matches[2])" } else { "ROW $f|$c|$a|NONE" } } }
  Remove-Item $f,"$f.aclip" }
