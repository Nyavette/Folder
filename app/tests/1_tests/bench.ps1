# 由 app/tests/main.py 啟動專屬 demo，使用原本的資料夾、搜尋字及三輪暖機後量測。
param([switch]$List, [Parameter(Mandatory)][string]$Report, [string]$Exe,
      [int]$DemoPid, [int]$Rounds = 3)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = $utf8 = [System.Text.UTF8Encoding]::new($false)
function Read-BenchmarkList($name) {
    $file = "$PSScriptRoot\bench-$name.local.txt"
    if (!(Test-Path -LiteralPath $file)) { $file = "$PSScriptRoot\bench-$name.txt" }
    Get-Content -LiteralPath $file -Encoding UTF8
}
$dirs = @(Read-BenchmarkList "dirs" | Where-Object { $_ } | ForEach-Object { [Environment]::ExpandEnvironmentVariables($_) })
$terms = @(Read-BenchmarkList "terms" | Where-Object { $_ })
if (!$dirs.Count -or !$terms.Count) { throw '量測清單是空的' }
if ($List) {
    $cases = @(
        foreach ($d in $dirs) { "nav/$d"; "list/$d" }
        foreach ($t in $terms) { "search/$t" }
        'private_mb'
        'working_set_mb'
    )
    [IO.File]::WriteAllLines($Report, [string[]]$cases, $utf8)
    exit 0
}
if (!$DemoPid -or !$env:FOLDER_FM_DEMO_DIR -or !$env:TEST_WORK_DIR) { throw '請由 app/tests/main.py 執行' }
$logFile = Join-Path $env:FOLDER_FM_DEMO_DIR 'fm.log'
foreach ($d in $dirs) {
    if (!(Test-Path -LiteralPath $d -PathType Container)) { throw "無法量測，找不到資料夾 $d" }
}
function Invoke-Demo([string]$Action, [string]$Value) {
    $proc = Start-Process -FilePath $Exe -ArgumentList "--demo $Action `"$($Value.TrimEnd('\'))`"" -WindowStyle Hidden -PassThru
    $proc.WaitForExit()
    if ($proc.ExitCode) { throw "$Action $Value 失敗 ($($proc.ExitCode))" }
}
function LogSize { if (Test-Path $logFile) { (Get-Item $logFile).Length } else { 0 } }
function LogSince([long]$off) {
  if (-not (Test-Path $logFile)) { return @() }
  $b = [IO.File]::ReadAllBytes($logFile)
  if ($off -ge $b.Length) { return @() }
  $utf8.GetString($b, [int]$off, $b.Length - [int]$off) -split "`n" | Where-Object { $_ }
}
function Stat([double[]]$v) {
  if (-not $v -or $v.Count -eq 0) { return $null }
  $s = $v | Sort-Object
  [pscustomobject]@{ n = $s.Count; p50 = $s[[math]::Floor(0.5 * ($s.Count - 1))]; p95 = $s[[math]::Floor(0.95 * ($s.Count - 1))]; max = $s[-1] }
}

Write-Host "暖身中…"
foreach ($d in $dirs) { Invoke-Demo '--test-nav' $d }
foreach ($t in $terms) { Invoke-Demo '--test-filter' $t }
Invoke-Demo '--test-filter' ''

$off = LogSize
for ($r = 1; $r -le $Rounds; $r++) {
  Write-Host "第 $r / $Rounds 輪"
  foreach ($d in $dirs) { Invoke-Demo '--test-nav' $d }
  foreach ($t in $terms) { Invoke-Demo '--test-filter' $t }
  Invoke-Demo '--test-filter' ''
}
# 依實際記錄核對順序、每項的三次樣本與每個計時欄位。缺欄不得轉成 0。
$lines = @(LogSince $off | Where-Object { $_ -match '^(nav|search)\t' })
$nav = @()
$navList = @()
$search = @()
$done = @()
$i = 0
for ($r = 1; $r -le $Rounds; $r++) {
    foreach ($d in $dirs) {
        $line = $lines[$i++]
        if ($line -notmatch '^nav\t([^\t]+)\t\d+ items\tlist (\d+\.\d+) ms\ttotal (\d+\.\d+) ms$' -or $Matches[1] -cne $d) {
            throw "第 $r 輪切換或讀取 $d 的記錄異常 ($line)"
        }
        $navList += [double]$Matches[2]
        $nav += [double]$Matches[3]
        if ($r -eq $Rounds) { $done += "nav/$($Matches[1])", "list/$($Matches[1])" }
    }
    foreach ($t in $terms) {
        $line = $lines[$i++]
        if ($line -notmatch '^search\t([^\t]+)\t[\d,]+ hits\t(\d+\.\d+) ms$' -or $Matches[1] -cne $t) {
            throw "第 $r 輪搜尋 $t 的記錄異常 ($line)"
        }
        $search += [double]$Matches[2]
        if ($r -eq $Rounds) { $done += "search/$($Matches[1])" }
    }
}
if ($i -ne $lines.Count) { throw '有非預期的量測記錄' }
$proc = Get-Process -Id $DemoPid
$priv = [math]::Round($proc.PrivateMemorySize64 / 1MB)
$ws = [math]::Round($proc.WorkingSet64 / 1MB)

$ns = Stat $nav
$ss = Stat $search
$rows = @(
  [pscustomobject]@{ 項目 = '切換資料夾（含畫面更新）'; s = $ns }
  [pscustomobject]@{ 項目 = '　其中讀取資料夾'; s = Stat $navList }
  [pscustomobject]@{ 項目 = '搜尋'; s = $ss }
)
Write-Host ""
'{0,-16} {1,6} {2,9} {3,9} {4,9}' -f '項目', '次數', 'p50 ms', 'p95 ms', 'max ms'
foreach ($x in $rows) { if ($x.s) { '{0,-16} {1,6} {2,9:N2} {3,9:N2} {4,9:N2}' -f $x.項目, $x.s.n, $x.s.p50, $x.s.p95, $x.s.max } }
if (!$priv -or !$ws) { throw '無法量測記憶體' }
$done += 'private_mb', 'working_set_mb'
"記憶體：私有 $priv MB，工作集 $ws MB"

# 記錄並和上一次比較
$resFile = "$env:TEST_WORK_DIR\bench-results.tsv"
$exeTime = (Get-Item $Exe).LastWriteTime.ToString('yyyy-MM-dd HH:mm')
$rec = "{0}`t{1}`t{2}`t{3:N2}`t{4:N2}`t{5:N2}`t{6:N2}`t{7}" -f (Get-Date).ToString('yyyy-MM-dd HH:mm'), (Split-Path $Exe -Leaf), $exeTime, $ns.p50, $ns.p95, $ss.p50, $ss.p95, $priv
$prev = $null
if (Test-Path $resFile) { $prev = Get-Content $resFile -Encoding UTF8 | Select-Object -Skip 1 | Select-Object -Last 1 }
else { [IO.File]::WriteAllText($resFile, "time`texe`tbuilt`tnav_p50`tnav_p95`tsearch_p50`tsearch_p95`tprivate_mb`n", $utf8) }
[IO.File]::AppendAllText($resFile, $rec + "`n", $utf8)
if ($prev) {
  $p = $prev -split "`t"
  "上一次（$($p[0])）：切換 p50 $($p[3]) / p95 $($p[4]) ms，搜尋 p50 $($p[5]) / p95 $($p[6]) ms，私有記憶體 $($p[7]) MB"
}

[IO.File]::WriteAllLines($Report, [string[]]($done | ForEach-Object { "PASS  $_" }), $utf8)
