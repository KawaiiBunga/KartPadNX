# Publishes a new builder release in one go. The web builder switches to it by itself within
# 10 minutes, and players' PC builders can download it from GitHub Releases.
#
#   powershell -ExecutionPolicy Bypass -File aio\publish.ps1 0.2.0
#   powershell -ExecutionPolicy Bypass -File aio\publish.ps1 0.2.0 -Notes "Retro Rewind 6.13.5, mods tab"
#
# It: checks your changes are committed, pushes main, builds the launcher (launcher\build-native.ps1,
# no Docker), builds the release (aio\release.ps1, about 20 minutes), and creates the GitHub release
# with KartPadNX-Builder.zip attached, tagged at the commit it pushed. Releases are marked
# pre-release unless you pass -Stable. It also attaches the launcher's in-app update: the game-free
# mkw-launcher.nro, manifest.json and its Ed25519 signature manifest.json.sig (launcher\source\net\README.md).
#
# One-time setup: install the GitHub CLI and log in, and give Python the signing library:
#   winget install GitHub.cli
#   gh auth login
#   python -m pip install cryptography
# The first run also makes the update signing key (private\release\mkw-release-ed25519.key, or the file
# KPNX_RELEASE_KEY names) and pins it in launcher\source\net\release_key.h; commit that file and run again.
# Keep a backup of the key: without it, players have to install the next launcher by hand.
#
# Still needs a Docker source build first (aio\release.ps1 -BuildRoot, docs/BUILDING-SWITCH.md) when
# the runtime, Aurora, Dawn or the renderer shaders changed; release.ps1 stops and says so.
param([Parameter(Mandatory = $true)][string]$Version, [string]$Notes = "", [switch]$Stable)
$ErrorActionPreference = "Stop"
$aio = $PSScriptRoot
$repo = Split-Path -Parent $aio
Set-Location $repo

function Need($ok, $message) { if (-not $ok) { Write-Host "`n$message" -ForegroundColor Red; exit 1 } }
function Run($exe) { & $exe @args; if ($LASTEXITCODE) { throw "$exe $($args -join ' ') failed (exit $LASTEXITCODE)" } }
# Exit code of a check whose failure is an answer, not an error (PowerShell 5.1 turns redirected
# native stderr into a terminating error under "Stop").
function ExitCode($exe) {
    $ErrorActionPreference = "Continue"
    & $exe @args 2>&1 | Out-Null
    return $LASTEXITCODE
}

# Tools: the GitHub CLI, and git (on PATH, or the one GitHub Desktop ships).
$gh = (Get-Command gh -ErrorAction SilentlyContinue).Source
if (-not $gh -and (Test-Path "$env:ProgramFiles\GitHub CLI\gh.exe")) { $gh = "$env:ProgramFiles\GitHub CLI\gh.exe" }
Need $gh "The GitHub CLI isn't installed. Run these once, then try again:`n  winget install GitHub.cli`n  gh auth login"
Need ((ExitCode $gh auth status) -eq 0) "The GitHub CLI isn't logged in. Run this once, then try again:`n  gh auth login"
$git = (Get-Command git -ErrorAction SilentlyContinue).Source
if (-not $git) {
    $git = Get-ChildItem "$env:LOCALAPPDATA\GitHubDesktop\app-*\resources\app\git\cmd\git.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
}
Need $git "git not found (install Git or GitHub Desktop)."
$python = (Get-Command python -ErrorAction SilentlyContinue).Source
Need $python "Python isn't on PATH (install it from python.org, then try again)."
Need ((ExitCode $python -c "import cryptography") -eq 0) "Signing the launcher update needs one Python package. Run this once, then try again:`n  `"$python`" -m pip install cryptography"
$key = if ($env:KPNX_RELEASE_KEY) { $env:KPNX_RELEASE_KEY } else { Join-Path $repo "private\release\mkw-release-ed25519.key" }
if (-not (Test-Path $key)) {
    # First publish with the updater: the signing key, and its public half pinned in the launcher.
    Run $python (Join-Path $repo "builder\sign-manifest.py") --gen-key $key --write-header
    Need $false "Made the launcher update signing key $key (back it up somewhere safe).`nlauncher\source\net\release_key.h now pins it: commit that file in GitHub Desktop, then run this again."
}

# The release's tag must hold exactly the code it was built from (the web builder reads its scripts there).
Need ((& $git rev-parse --abbrev-ref HEAD) -eq "main") "Switch to the main branch first."
Need (-not (& $git status --porcelain --untracked-files=no)) "You have uncommitted changes. Commit them in GitHub Desktop, then run this again."
Need ((ExitCode $gh release view $Version) -ne 0) "A release called $Version already exists. Pick a new version number."

Write-Host "`n== push main" -ForegroundColor Cyan
Run $gh auth setup-git
Run $git push origin main
$commit = (& $git rev-parse HEAD).Trim()

Write-Host "`n== launcher" -ForegroundColor Cyan
$launcher = Join-Path $aio "out\launcher"
Run powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo "launcher\build-native.ps1") -Out $launcher

Write-Host "`n== release build (about 20 minutes)" -ForegroundColor Cyan
Run powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $aio "release.ps1") -Launcher $launcher
$zip = Join-Path $aio "out\KartPadNX-Builder.zip"

if (-not $Notes) { $Notes = "KartPadNX builder $Version. Download KartPadNX-Builder.zip, or build on the website." }

Write-Host "`n== launcher update (game-free, signed)" -ForegroundColor Cyan
# The same ELF the builder packs games into, so players' launchers compare equal to it (code_sha256).
$update = Join-Path $aio "out\update"
New-Item -ItemType Directory -Force $update | Out-Null
$nro = Join-Path $update "mkw-launcher.nro"
$manifest = Join-Path $update "manifest.json"
$sig = Join-Path $update "manifest.json.sig"
Run $python (Join-Path $aio "pipeline\nxtools.py") elf2nro (Join-Path $launcher "mkw_launcher.elf") $nro `
    "--icon=$(Join-Path $repo 'launcher\assets\icon.jpg')" "--nacp=$(Join-Path $launcher 'mkw-launcher.nacp')" `
    "--romfsdir=$(Join-Path $repo 'launcher\romfs')"
Run $python (Join-Path $repo "builder\list-nro-romfs.py") $nro --game-free
$channel = if ($Stable) { "stable" } else { "beta" }
Run $python (Join-Path $repo "builder\make-manifest.py") $nro $Version --tag $Version --channel $channel --changelog $Notes --output $manifest
Run $python (Join-Path $repo "builder\sign-manifest.py") $manifest --key $key --output $sig

Write-Host "`n== GitHub release $Version" -ForegroundColor Cyan
$releaseArgs = @("release", "create", $Version, $zip, $nro, $manifest, $sig, "--target", $commit, "--title", $Version, "--notes", $Notes)
if (-not $Stable) { $releaseArgs += "--prerelease" }
Run $gh @releaseArgs
Write-Host "`nPublished $Version. The web builder switches to it within 10 minutes." -ForegroundColor Green
