# Unattended two-copy netplay test. Starts game\ and game2\ with a test copy of
# their settings, lets them play N seeded fights by themselves ([test] fights,
# src\mod\autotest.cpp), then checks both logs and compares the cost numbers
# with a baseline. Exit code 0 = PASS, 1 = FAIL. bsmod.ini is never changed.
#   tools\soak.ps1 -Fights 3
#   tools\soak.ps1 -Fights 3 -Set rollback.sprite_pages_out=0     (A/B a setting)
#   tools\soak.ps1 -Fights 10 -SaveBaseline
#   tools\soak.ps1 -Fights 1 -Replay replay-20261201-075146.bsr  (quick check, one copy)
#   tools\soak.ps1 -Fights 4 -Seed 7            (random characters, stages and inputs)
#   tools\soak.ps1 -Fights 1 -Seed 7 -Drop kill    (one copy is closed mid-fight; the other must carry on)
#   tools\soak.ps1 -Fights 1 -Seed 7 -Drop freeze -FreezeSeconds 15    (one copy stops responding for a while)
# Logs and report: test-runs\<time>\. Needs game\macro.bin (record with Home).
param(
    [int] $Fights = 3,
    [string[]] $Set = @(),          # section.key=value, for both copies
    [int] $MinutesPerFight = 6,
    [int] $Seed = 0,                # not 0: random picks and other inputs from this seed
    [switch] $SameStage,             # with -Seed: both copies on one stage (else each picks its own)
    [ValidateSet('', 'kill', 'freeze')] [string] $Drop = '',
    [int] $DropAfter = 0,           # seconds into fight 1; 0 = 15-90, from the seed
    [int] $DropCopy = 0,            # 1 or 2; 0 = from the seed
    [int] $FreezeSeconds = 15,
    [string] $Replay = '',          # one copy replays this .bsr (in game\replays) with scripted rollbacks instead
    [switch] $SaveBaseline
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$dirs = @((Join-Path $root 'game'), (Join-Path $root 'game2'))
if ($Replay) { $dirs = @($dirs[0]) }
$baselineFile = Join-Path $root 'tools\soak-baseline.json'
$inv = [Globalization.CultureInfo]::InvariantCulture
if ($Drop) {
    $dice = New-Object Random ($Seed + 1000)
    if (-not $DropAfter) { $DropAfter = $dice.Next(15, 90) }
    if (-not $DropCopy) { $DropCopy = $dice.Next(1, 3) }
    $MinutesPerFight = [Math]::Max($MinutesPerFight, 9)  # the fight may end by its timers
}
$long = $Drop -eq 'kill' -or ($Drop -and $FreezeSeconds -ge 10)  # netplay gives up after 10 s

if (Get-Process game -ErrorAction SilentlyContinue | Where-Object { $_.Path -and ($dirs -contains (Split-Path $_.Path)) }) {
    throw 'A game copy is already running - close it first.'
}
if (-not (Test-Path (Join-Path $dirs[0] 'macro.bin'))) { throw 'No game\macro.bin - record the menus once with Home.' }

# Each copy commits about $gbPerCopy GB in a fight (heaps + snapshot). Running out
# would take other programs down with it.
$gbPerCopy = 3.0
function Get-CommitFree { (Get-CimInstance Win32_OperatingSystem).FreeVirtualMemory / 1MB }
$free = Get-CommitFree
if ($free -lt $dirs.Count * $gbPerCopy + 1) {
    throw ("Not enough memory: {0:N1} GB free, {1:N0} GB wanted. Close something big first." -f $free, ($dirs.Count * $gbPerCopy + 1))
}

$run = Join-Path $root ('test-runs\' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $run | Out-Null

function Set-IniValue([string[]] $lines, [string] $section, [string] $key, [string] $value) {
    $out = New-Object Collections.Generic.List[string]
    $in = $false; $done = $false
    foreach ($l in $lines) {
        if ($l -match '^\s*\[(.+?)\]') {
            $in = $Matches[1] -eq $section
            $out.Add($l)
            if ($in -and -not $done) { $out.Add("$key=$value"); $done = $true }
            continue
        }
        if ($in -and $l -match ('^\s*' + [regex]::Escape($key) + '\s*=')) { continue }
        $out.Add($l)
    }
    if (-not $done) { $out.Add("[$section]"); $out.Add("$key=$value") }
    return $out.ToArray()
}

function Read-Log([string] $path) {  # the game still has it open for writing
    $fs = New-Object IO.FileStream($path, 'Open', 'Read', 'ReadWrite, Delete')
    try { return (New-Object IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Dispose() }
}

$procs = @()
$fail = New-Object Collections.Generic.List[string]
$started = Get-Date
try {
    foreach ($d in $dirs) {
        $ini = [IO.File]::ReadAllLines((Join-Path $d 'bsmod.ini'))
        $ini = Set-IniValue $ini 'test' 'fights' $Fights
        $ini = Set-IniValue $ini 'replay' 'record' 0
        if ($Seed) {
            $ini = Set-IniValue $ini 'test' 'random_select' $Seed
            if (-not $SameStage) { $ini = Set-IniValue $ini 'test' 'stage_seed' ($Seed * 2 + 1 + [array]::IndexOf($dirs, $d)) }
            $ini = Set-IniValue $ini 'netplay' 'input_seed' ($Seed * 2 + [array]::IndexOf($dirs, $d))
        }
        if ($Replay) {
            $ini = Set-IniValue $ini 'netplay' 'mode' 3
            $ini = Set-IniValue $ini 'replay' 'file' "replays/$(Split-Path $Replay -Leaf)"
            $ini = Set-IniValue $ini 'replay' 'rollback_test' 1
        }
        foreach ($s in $Set) {
            if ($s -notmatch '^([^.]+)\.([^=]+)=(.*)$') { throw "-Set wants section.key=value, got '$s'" }
            $ini = Set-IniValue $ini $Matches[1] $Matches[2] $Matches[3]
        }
        $testIni = Join-Path $run ((Split-Path $d -Leaf) + '.ini')
        [IO.File]::WriteAllLines($testIni, $ini, [Text.Encoding]::ASCII)
        $env:BSMOD_INI = $testIni
        $procs += Start-Process (Join-Path $d 'game.exe') -WorkingDirectory $d -PassThru
        Start-Sleep 3
    }
    Remove-Item Env:BSMOD_INI
    $logs = @($dirs | ForEach-Object { Join-Path $_ 'bsmod.log' })
    $deadline = $started.AddMinutes(2 + $Fights * $MinutesPerFight)
    $peak = @(0.0, 0.0)
    $size = @(0, 0); $grew = @((Get-Date), (Get-Date)); $oneGone = $null
    $dropped = $false; $fightAt = $null
    while ($true) {
        Start-Sleep 5
        $now = Get-Date
        if ($Drop -and -not $dropped) {
            if (-not $fightAt -and (Read-Log $logs[0]) -match 'netplay last 10 s') { $fightAt = $now }
            if ($fightAt -and ($now - $fightAt).TotalSeconds -ge $DropAfter) {
                $dropped = $true
                $v = $procs[$DropCopy - 1]
                if ($Drop -eq 'kill') { Stop-Process -Id $v.Id -Force -Confirm:$false }
                else {
                    if (-not ('SoakNt' -as [type])) {
                        Add-Type 'using System; using System.Runtime.InteropServices; public static class SoakNt { [DllImport("ntdll.dll")] public static extern int NtSuspendProcess(IntPtr h); [DllImport("ntdll.dll")] public static extern int NtResumeProcess(IntPtr h); }'
                    }
                    [void][SoakNt]::NtSuspendProcess($v.Handle)
                    Start-Sleep $FreezeSeconds
                    [void][SoakNt]::NtResumeProcess($v.Handle)
                }
                $now = Get-Date; $grew = @($now, $now)
            }
        }
        if ((Get-CommitFree) -lt 0.8) { $fail.Add('the PC is almost out of memory - run stopped'); break }
        $alive = @($procs | Where-Object { -not $_.HasExited })
        if ($alive.Count -eq 0) { break }
        if ($alive.Count -lt $dirs.Count -and -not ($dropped -and $long)) {
            if (-not $oneGone) { $oneGone = $now }
            elseif (($now - $oneGone).TotalSeconds -gt 60) { $fail.Add('one copy closed, the other kept running'); break }
        }
        for ($i = 0; $i -lt $dirs.Count; ++$i) {
            if ($procs[$i].HasExited) { continue }
            $procs[$i].Refresh()
            $peak[$i] = [Math]::Max($peak[$i], $procs[$i].PagedMemorySize64 / 1GB)
            $n = (Get-Item $logs[$i]).Length
            if ($n -ne $size[$i]) { $size[$i] = $n; $grew[$i] = $now }
            elseif (($now - $grew[$i]).TotalSeconds -gt 60) { $fail.Add("copy $($i + 1) hung (no log output for 60 s)") }
            $t = Read-Log $logs[$i]
            if ($t -match 'FIRST DESYNC at frame (\d+)') { $fail.Add("desync at frame $($Matches[1]) (stopped early)") }
            if ($t -match 'heap: OUT OF MEMORY') { $fail.Add("copy $($i + 1) ran out of memory") }
        }
        if ($now -gt $deadline) { $fail.Add('time limit reached') }
        if ($fail.Count) { Start-Sleep 5; break }  # let the desync report reach the log
    }
} finally {
    Remove-Item Env:BSMOD_INI -ErrorAction SilentlyContinue
    foreach ($p in $procs) { if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force -Confirm:$false } }
}
Start-Sleep 1

function Get-Metrics([string] $t) {
    $r = @{ rb = 0.0; rs = 0.0; ms = 0.0; st = 0.0; n = 0; ld = 0.0; lds = 0.0; sv = 0.0; work = 0.0; over = 0.0; fps = @() }
    foreach ($m in [regex]::Matches($t, 'netplay last 10 s: \d+ frames, (\d+) rollbacks \((\d+) frames re-simulated, deepest \d+, avg ([\d.]+) ms, max [\d.]+ ms\), (\d+) stalls')) {
        $k = [double]$m.Groups[1].Value
        $r.n++; $r.rb += $k; $r.rs += [double]$m.Groups[2].Value
        $r.ms += $k * [double]::Parse($m.Groups[3].Value, $inv); $r.st += [double]$m.Groups[4].Value
    }
    foreach ($m in [regex]::Matches($t, 'after (\d+) loads avg ([\d.]+) ms\)')) {
        $k = [double]$m.Groups[1].Value; $r.lds += $k; $r.ld += $k * [double]::Parse($m.Groups[2].Value, $inv)
    }
    $s = [regex]::Matches($t, 'netplay last 10 s: saves on \d+ of \d+ frames \(avg ([\d.]+) ms\) \| netplay work per frame avg ([\d.]+) ms, max [\d.]+ ms, (\d+) frames over')
    foreach ($m in $s) {
        $r.sv += [double]::Parse($m.Groups[1].Value, $inv); $r.work += [double]::Parse($m.Groups[2].Value, $inv); $r.over += [double]$m.Groups[3].Value
    }
    foreach ($m in [regex]::Matches($t, 'frame times \(netplay fight.*? = ([\d.]+) fps')) { $r.fps += [double]::Parse($m.Groups[1].Value, $inv) }
    # Game speed: 600 fight frames between two of these lines of one fight.
    $speed = @(); $prev = $null
    foreach ($l in ($t -split "`n")) {
        if ($l -match 'fight \d+ started') { $prev = $null }
        elseif ($l -match '^\[(\d+:\d+:[\d.]+)\] netplay last 10 s: 600 frames, \d+ rollbacks') {
            $at = [TimeSpan]::Parse($Matches[1], $inv)
            if ($prev -and ($at - $prev).TotalSeconds -gt 1) { $speed += 600 / ($at - $prev).TotalSeconds }
            $prev = $at
        }
    }
    if (-not $r.n -or -not $r.rb -or -not $s.Count -or -not $r.lds) { return $null }
    return [ordered]@{
        'game frames per s (goal 60)' = [Math]::Round(($speed | Measure-Object -Average).Average, 1)
        'fps (fight average)'       = [Math]::Round(($r.fps | Measure-Object -Average).Average, 1)
        'stalls per 600 frames'           = [Math]::Round($r.st / $r.n, 1)
        'rollbacks per 10 s'        = [Math]::Round($r.rb / $r.n, 1)
        'frames re-run per rollback'= [Math]::Round($r.rs / $r.rb, 1)
        'rollback ms'               = [Math]::Round($r.ms / $r.rb, 2)
        'load ms'                   = [Math]::Round($r.ld / $r.lds, 2)
        'save ms'                   = [Math]::Round($r.sv / $s.Count, 2)
        'netplay work ms per frame' = [Math]::Round($r.work / $s.Count, 2)
        'frames over 16.7 ms per 10 s' = [Math]::Round($r.over / $s.Count, 1)
    }
}

$metrics = @()
for ($i = 0; $i -lt $dirs.Count; ++$i) {
    $copy = "copy $($i + 1)"
    $isVictim = $Drop -and $i -eq $DropCopy - 1
    $t = Read-Log $logs[$i]
    [IO.File]::WriteAllText((Join-Path $run "copy$($i + 1).log"), $t)
    if ($isVictim -and $Drop -eq 'kill') { continue }  # closed on purpose
    $over = [regex]::Matches($t, 'netplay: fight over \((.*?)\) - (\d+) frames')
    if ($long) {
        if (-not $dropped) { $fail.Add('the fight ended before the drop') }
        elseif ($t -notmatch 'netplay stops') { $fail.Add("$copy did not notice that the other one was gone") }
        if (-not $isVictim -and $t -match 'WATCHDOG.*') { $fail.Add("$copy got stuck: $($Matches[0].Trim())") }
    } elseif ($Replay) {
        $good = [regex]::Matches($t, 'replay: playback ended at frame \d+ - all (\d+) checked frames matched').Count
        if ($t -match 'replay: playback ended.*DIVERGED.*') { $fail.Add($Matches[0].Trim()) }
        if ($t -match 'replay: WARNING.*') { $fail.Add($Matches[0].Trim()) }
        if ($good -ne $Fights) { $fail.Add("$good of $Fights replays matched the recording") }
    } else {
        $good = @($over | Where-Object { $_.Groups[1].Value -eq 'fight finished' }).Count
        if ($good -ne $Fights) { $fail.Add("$copy finished $good of $Fights netplay fights") }
    }
    if ($t -notmatch 'autotest: DONE') { $fail.Add("$copy did not finish the run" + $(if ($t -match 'autotest: (STUCK.*|NO MENU.*)') { " ($($Matches[1].Trim()))" })) }
    foreach ($m in [regex]::Matches($t, 'sync check - (\d+) checksums matched, (\d+) DESYNCS')) {
        if ([int]$m.Groups[2].Value) { $fail.Add("$copy had $($m.Groups[2].Value) desynced frames in a fight") }
        elseif ($long) { }
        elseif (-not [int]$m.Groups[1].Value) { $fail.Add("$copy had a fight with no checksums compared") }
    }
    if ($t -cmatch '(?m)^.*FATAL:.*$') { $fail.Add("$copy crash log: $($Matches[0].Trim())") }
    $metrics += , (Get-Metrics $t)
}

# Both copies must have had the same fights, or the run says nothing.
$chars = @()
for ($i = 0; $i -lt $dirs.Count; ++$i) {
    $t = [IO.File]::ReadAllText((Join-Path $run "copy$($i + 1).log"))
    $chars += , @([regex]::Matches($t, 'autotest: characters (\w+ vs \w+)') | ForEach-Object { $_.Groups[1].Value })
}
if ($dirs.Count -eq 2 -and -not $Drop -and ($chars[0] -join ',') -ne ($chars[1] -join ',')) {
    $fail.Add("the copies had different characters: $($chars[0] -join ', ') / $($chars[1] -join ', ')")
}

$out = New-Object Collections.Generic.List[string]
$mins = [Math]::Round(((Get-Date) - $started).TotalMinutes, 1)
$out.Add($(if ($fail.Count) { 'FAIL' } else { 'PASS' }) + " - $Fights fights, $mins min" + $(if ($Set) { ", $($Set -join ' ')" }))
if ($Drop) { $out[0] += ", copy $DropCopy " + $(if ($Drop -eq 'kill') { 'closed' } else { "frozen $FreezeSeconds s" }) + " $DropAfter s into the fight" }
if ($Seed) { $out[0] += ", seed $Seed" }
if ($chars[0].Count) { $out.Add("  fights: $($chars[0] -join ', ')") }
$stages = @(for ($i = 0; $i -lt $dirs.Count; ++$i) {
    $t = [IO.File]::ReadAllText((Join-Path $run "copy$($i + 1).log"))
    , @([regex]::Matches($t, 'stage music (\d+) KB') | ForEach-Object { $_.Groups[1].Value })
})
if ($Seed -and $stages[0].Count) { $out.Add("  stages by music size (KB): " + (($stages | ForEach-Object { $_ -join ', ' }) -join '  |  ')) }
foreach ($f in ($fail | Select-Object -Unique)) { $out.Add("  ! $f") }
if (-not $Replay -and $metrics[0] -and $metrics[1]) {
    $base = if (Test-Path $baselineFile) { Get-Content $baselineFile -Raw | ConvertFrom-Json } else { $null }
    $out.Add(('  {0,-30}{1,10}{2,10}{3,12}' -f '', 'copy 1', 'copy 2', 'baseline'))
    $mean = [ordered]@{}
    foreach ($k in $metrics[0].Keys) {
        $mean[$k] = [Math]::Round(($metrics[0][$k] + $metrics[1][$k]) / 2, 2)
        $out.Add(('  {0,-30}{1,10}{2,10}{3,12}' -f $k, $metrics[0][$k], $metrics[1][$k], $(if ($base) { $base.metrics.$k } else { '-' })))
    }
    if ($base) { $out.Add("  baseline: $($base.what)") }
    if ($SaveBaseline -and -not $fail.Count) {
        $commit = git -C $root rev-parse --short HEAD
        @{ what = "$(Get-Date -Format 'yyyy-MM-dd'), $Fights fights, $commit $($Set -join ' ')".Trim(); metrics = $mean } |
            ConvertTo-Json | Out-File $baselineFile -Encoding utf8
        $out.Add('  saved as the new baseline')
    }
}
$out.Add("  peak memory per copy: " + (($peak[0..($dirs.Count - 1)] | ForEach-Object { '{0:N1} GB' -f $_ }) -join ', '))
$out.Add("  logs: $run")
$out | Out-File (Join-Path $run 'report.txt') -Encoding utf8
$out
exit $(if ($fail.Count) { 1 } else { 0 })
