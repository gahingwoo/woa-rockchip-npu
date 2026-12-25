# A conversation nearly as long as the context, with the memory really gone: a ballast process keeps the rest.
param([int]$Avail,[int]$Real,[string]$Ctx,[string]$Model)
$ErrorActionPreference='Stop'
Add-Type @"
using System; using System.Runtime.InteropServices;
public class B { [DllImport("kernel32")] static extern IntPtr VirtualAlloc(IntPtr a, UIntPtr n, uint t, uint p);
 [DllImport("kernel32",SetLastError=true)] static extern bool VirtualLock(IntPtr a, UIntPtr n);
 [DllImport("kernel32",SetLastError=true)] static extern bool SetProcessWorkingSetSize(IntPtr p, IntPtr a, IntPtr b);
 [DllImport("kernel32")] static extern IntPtr GetCurrentProcess();
 public static long Hold(long mb) { long held=0; SetProcessWorkingSetSize(GetCurrentProcess(), (IntPtr)((mb+200)<<20), (IntPtr)((mb+400)<<20));
  while (held<mb) { IntPtr p=VirtualAlloc(IntPtr.Zero,(UIntPtr)(64u<<20),0x3000,4); if(p==IntPtr.Zero||!VirtualLock(p,(UIntPtr)(64u<<20))) break; held+=64; } return held; } }
"@
Add-Type -AssemblyName Microsoft.VisualBasic; $ci=New-Object Microsoft.VisualBasic.Devices.ComputerInfo
$pf=New-Object Diagnostics.PerformanceCounter('Paging File','% Usage','_Total'); $pg=New-Object Diagnostics.PerformanceCounter('Memory','Pages Input/sec'); $null=$pg.NextValue()
$held=[B]::Hold([long]($ci.AvailablePhysicalMemory/1MB)-$Real); "ballast $held MB, free $([int]($ci.AvailablePhysicalMemory/1MB)) MB"
$env:CHARSIU_MEM_AVAIL_MB="$Avail"; $env:CHARSIU_MEM_VERBOSE='1'
$e=@{CHARSIU_SOC='rk3576';CHARSIU_NPU='1';CHARSIU_NPU_QUANT='1';CHARSIU_NPU_W4V='1';CHARSIU_NPU_KMAX='1024';CHARSIU_NPU_W4_GROUP='1024';CHARSIU_NPU_MAXN='262144';CHARSIU_COEF_ELEMS='65536';CHARSIU_ACLIP_SELFCAL='0';CHARSIU_NO_WCACHE='1'}
foreach($k in $e.Keys){ Set-Item "Env:$k" $e[$k] }
$port=18200+(Get-Random 700); $c=if($Ctx){"-c $Ctx "}else{''}
$q=Start-Process (Resolve-Path pkg\charsiu_serve.exe).Path -ArgumentList "$Model $c--host 127.0.0.1 --port $port" -PassThru -NoNewWindow -RedirectStandardError f.e -RedirectStandardOutput f.o; $null=$q.Handle
for($i=0;$i -lt 600 -and -not ($r=(Get-Content f.e,f.o -EA 0 | ? {$_ -match 'ready on'}));$i++){ if($q.HasExited){break}; Start-Sleep 1 }
"ready after $i s: $r"; Get-Content f.e | ? {$_ -match 'charsiu: memory|This model|this model|answers may'}
if("$r" -notmatch 'ctx (\d+)\)'){ 'no server'; exit 1 }; $n=[int]$Matches[1]
$job={ param($port,$body) $w=[Net.WebRequest]::Create("http://127.0.0.1:$port/v1/chat/completions"); $w.Method='POST'; $w.ContentType='application/json'; $w.Timeout=1500000; $w.ReadWriteTimeout=1500000; $b=[Text.Encoding]::UTF8.GetBytes($body); $w.ContentLength=$b.Length; $s=$w.GetRequestStream(); $s.Write($b,0,$b.Length); $s.Close(); try{ $x=$w.GetResponse() }catch{ $x=$_.Exception.InnerException.Response }; (New-Object IO.StreamReader($x.GetResponseStream())).ReadToEnd() }
function Ask($words,$max){ $t=(0..($words-1) | % { "item $_ is number $($_*7 % 97)." }) -join ' '; $body=@{model='x';temperature=0;max_tokens=$max;messages=@(@{role='user';content="$t What is number of item 3?"})}|ConvertTo-Json -Depth 5
  $j=Start-Job $job -ArgumentList $port,$body; $sw=[Diagnostics.Stopwatch]::StartNew(); $min=99999; $pmax=0; while($j.State -eq 'Running'){ Start-Sleep -Milliseconds 500; $f=[int]($ci.AvailablePhysicalMemory/1MB); if($f -lt $min){$min=$f}; $p=$pg.NextValue(); if($p -gt $pmax){$pmax=$p} }
  $o=Receive-Job $j; Remove-Job $j; try{ $z=$o|ConvertFrom-Json }catch{ $z=$null }; $q.Refresh()
  [pscustomobject]@{ P=$z.usage.prompt_tokens; C=$z.usage.completion_tokens; S=[math]::Round($sw.Elapsed.TotalSeconds,1); Min=$min; Pages=[int]$pmax; WS=[int]($q.WorkingSet64/1MB); Priv=[int]($q.PrivateMemorySize64/1MB); Alive=-not $q.HasExited; Text="$($z.choices[0].message.content)$($z.error.message)" } }
$a=Ask 20 8; $per=($a.P-20)/20; "short: $($a.P) + $($a.C) tokens in $($a.S) s, least free $($a.Min) MB, working set $($a.WS), private $($a.Priv)"
$w=[int](($n-110)/$per); $b=Ask $w 90; "FILL ctx $n plan $Avail real $Real : $($b.P) + $($b.C) of $n tokens in $($b.S) s, least free $($b.Min) MB, pages in/s at most $($b.Pages), page file $([int]$pf.NextValue()) %, working set $($b.WS), private $($b.Priv), alive $($b.Alive)"; "   $($b.Text.Substring(0,[math]::Min(160,$b.Text.Length)))"
if(-not $q.HasExited){ Stop-Process -Id $q.Id -Force }
