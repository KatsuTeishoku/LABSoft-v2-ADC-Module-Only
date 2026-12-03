<#
.SYNOPSIS
  Copies the Raspberry Pi WebServer source (over the Samba share) into WebServer/Oscilloscope/ in this repo.

.DESCRIPTION
  The Pi is where WebServer code is edited. This mirrors it into the repo so it can be
  committed and pushed from the PC. It does NOT commit or push; review `git status` first.

  Compiled binaries, .exe files, PDFs, and the Pi's own .git/.vscode folders are skipped.
  /MIR makes WebServer/Oscilloscope/ match the Pi exactly, so do not edit WebServer/Oscilloscope/ on the PC.

.EXAMPLE
  .\sync-webserver.ps1
  .\sync-webserver.ps1 -Source "Z:\test\websockets"
  .\sync-webserver.ps1 -DryRun
#>
param(
    [string]$Source = "Z:\test\websockets",
    [switch]$DryRun
)

$dest = Join-Path $PSScriptRoot "WebServer\Oscilloscope"

if (-not (Test-Path -LiteralPath $Source)) {
    Write-Error "Pi share not found: $Source. Is the Samba drive (Z:) connected?"
    exit 1
}

$roboArgs = @(
    $Source, $dest, "/MIR",
    "/XD", (Join-Path $Source ".git"), (Join-Path $Source ".vscode"), (Join-Path $Source "-p"),
    "/XF", "*.exe", "*.pdf", "rpi_adc_stream", "rpi_adc_stream_web", "rpi_disp_dma", "rpi_websocket_server",
    "/NJH", "/NP"
)
if ($DryRun) { $roboArgs += "/L" }

robocopy @roboArgs
$code = $LASTEXITCODE
# robocopy: 0-7 = success (bit flags), 8+ = failure
if ($code -ge 8) { Write-Error "robocopy failed (exit $code)"; exit $code }

Write-Host ""
if ($DryRun) { Write-Host "Dry run only; nothing was changed." -ForegroundColor Yellow; exit 0 }

git -C $PSScriptRoot status --short -- WebServer/Oscilloscope
Write-Host ""
Write-Host "Review the changes above, then:" -ForegroundColor Cyan
Write-Host "  git add -A; git commit -m `"Update WebServer from Pi`"; git push"
exit 0
