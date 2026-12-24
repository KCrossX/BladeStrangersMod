# Plays BSIM by itself in one game copy, and checks the log. Exit code 0 = PASS.
#   tools\bsim-autoplay\run.ps1 -Fights 2                    (release build: speed, pictures, save and load)
#   tools\bsim-autoplay\run.ps1 -Fights 1 -Build build -Stress   (test build: also BSIM's rollback stress tests)
# BSIM is built in WSL first. Steam has to run. Needs macro.bin from tools\soak.ps1's game copy.
param(
    [int] $Fights = 2,
    [int] $Seed = 1,
    [int] $FightTicks = 2400,        # how long the last fight goes on
    [int] $ReplayEvery = 540,        # ticks between two tests of saving and loading
    [string] $Build = 'build-release',
    [switch] $Stress,
    [int] $Training = 0,             # tests bsim_training.dll instead: 5 in training mode, 4 in versus against someone who blocks
    [switch] $FindFreeze,            # with -Training: only looks for a super, for its scene freeze
    [int] $Minutes = 9,
    [string] $Distro = 'Ubuntu-24.04',
    [string] $Repo = 'bsim',         # in the home folder there
    [string] $Game = 'game3'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path (Split-Path $PSScriptRoot)
$dir = Join-Path $root $Game
if (Get-Process game -ErrorAction SilentlyContinue | Where-Object { $_.Path -and (Split-Path $_.Path) -eq $dir }) { throw 'This game copy is already running.' }
if (-not (Get-Process steam -ErrorAction SilentlyContinue)) { throw 'Steam is not running.' }
$free = (Get-CimInstance Win32_OperatingSystem).FreeVirtualMemory / 1MB
if ($free -lt 5) { throw ('Not enough memory: {0:N1} GB free, 5 GB wanted.' -f $free) }

$env:WSL_UTF8 = '1'
$source = '/mnt/' + $PSScriptRoot.Substring(0, 1).ToLower() + $PSScriptRoot.Substring(2).Replace('\', '/')
$target = '/mnt/' + $dir.Substring(0, 1).ToLower() + $dir.Substring(2).Replace('\', '/')
$script = @"
set -e
cd ~/$Repo
mkdir -p '$target/bsim/extensions'
i686-w64-mingw32-g++ -std=c++20 -O2 -Wall -Wextra -shared -static -Isrc/shared '$source/autoplay.cpp' -o '$target/bsim/extensions/bsim_autoplay.dll' -lopengl32 -lgdi32
cp $Build/winmm.dll '$target/'
cp $Build/bsim/extensions/*.dll '$target/bsim/extensions/'
"@
$file = Join-Path $env:TEMP 'bsim-autoplay-build.sh'
[IO.File]::WriteAllText($file, $script.Replace("`r", ''))
wsl.exe -d $Distro -- bash ('/mnt/' + $file.Substring(0, 1).ToLower() + $file.Substring(2).Replace('\', '/'))
if ($LASTEXITCODE) { throw 'The build failed.' }
Copy-Item (Join-Path $root 'game\macro.bin') $dir -Force
@"
[netplay]
rollback_enabled=1
[state]
checks=0
[extension.autoplay]
fights=$Fights
seed=$Seed
fight_ticks=$FightTicks
replay_every=$ReplayEvery
stress=$([int][bool]$Stress)
training=$Training
find_freeze=$([int][bool]$FindFreeze)
[extension.training]
outside_training=$([int]($Training -eq 4))
hitstop=1
"@ | Set-Content (Join-Path $dir 'bsrollback.ini') -Encoding ascii
$log = Join-Path $dir 'bsrollback.log'
Remove-Item $log, (Join-Path $dir 'autoplay-*.ppm') -ErrorAction SilentlyContinue

$process = Start-Process (Join-Path $dir 'game.exe') -WorkingDirectory $dir -PassThru
if (-not $process.WaitForExit($Minutes * 60000)) {
    Stop-Process -Id $process.Id -Force
    'FAILED: still running after {0} minutes, stopped' -f $Minutes
}
$run = Join-Path $root ('test-runs\bsim-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $run | Out-Null
Copy-Item $log $run
Copy-Item (Join-Path $dir 'autoplay-*.ppm') $run -ErrorAction SilentlyContinue
$lines = Get-Content $log
$lines | Where-Object { $_ -match 'autoplay: (?!screen)|STRESS: |GEKKO: |extensions: .*(works|COULD|left out)|drawing:|CRASH|ABORT' } | ForEach-Object { $_ }
$text = $lines -join "`n"
$bad = @()
if ($text -notmatch 'autoplay: DONE') { $bad += 'did not finish' }
if ($text -match 'CRASH|ABORT') { $bad += 'crashed' }
if ($text -match 'autoplay: FAILED') { $bad += 'a part failed' }
if (-not $Training -and $text -notmatch 'pictures: [1-9]\d* compared, [1-9]\d* the same, 0 DIFFERENT') { $bad += 'pictures' }
if (-not $Training -and $text -match 'save and load: (\d+) replays, (\d+) the same, (\d+) refused' -and ($Matches[1] -ne $Matches[2] -or $Matches[1] -eq '0' -or $Matches[3] -ne '0')) { $bad += 'save and load' }
# Not all of them: other buttons change nothing while neither fighter can act.
if (-not $Training -and ($text -notmatch 'controls: (\d+) of (\d+) replays with other buttons came out different; 0 moments' -or [int]$Matches[1] -lt 1 -or [int]$Matches[1] -lt 0.8 * [int]$Matches[2])) { $bad += 'controls' }
if ($Stress -and $text -match '(STRESS|GEKKO):\s+DIFFERENT') { $bad += 'stress test' }
if ($Stress -and -not ($text -match 'F4 is done' -and $text -match 'F3 is done' -and $text -match 'GEKKO:\s+PASS')) { $bad += 'stress test not finished' }
if ($bad) { 'FAIL: ' + ($bad -join ', ') + "  ($run)"; exit 1 }
"PASS  ($run)"
