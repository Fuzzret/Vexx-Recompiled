param(
    # Seconds before the game is stopped automatically. 0 = run until you close it.
    [int]$TimeoutSecs = 0,
    # Diagnostics for bug hunting: profiler (game + GPU threads), stub log, and
    # the watchdog (which ENDS the run after 115 s). Implies -TimeoutSecs 120.
    [switch]$Diag
)
if ($Diag -and $TimeoutSecs -eq 0) { $TimeoutSecs = 120 }

$rel = Join-Path $PSScriptRoot "vexx\build\Release"
$exe = Join-Path $rel "Vexx.exe"
if (-not (Test-Path $exe)) { Write-Host "Vexx.exe not found - run '03 build the exe.ps1' first." -ForegroundColor Red; exit 1 }

# Stop any copy still running from an earlier launch.
Get-Process Vexx -ErrorAction SilentlyContinue | Stop-Process -Force

# Vexx links Microsoft's Direct3D into the game, so it drives the Xbox GPU
# directly. These turn on the toolkit's GPU emulation and give it a window.
$env:RECOMP_PB_EXEC       = "1"   # execute the game's GPU command stream
# Window: the GPU back end opens its own (resolution scale, F10 settings overlay).
# Set VEXX_WINDOW=toolkit before running to use the toolkit's framebuffer window instead.
if ($env:VEXX_WINDOW -eq "toolkit") { $env:RECOMP_FB_WINDOW = "1" }
else { Remove-Item Env:RECOMP_FB_WINDOW -ErrorAction SilentlyContinue }
$env:RECOMP_VBLANK        = "paced" # 60 Hz vblank interrupts; D3D hooks one and waits on it
$env:RECOMP_AC97_READY    = "1"   # emulated MCPX sound chip; Vexx links DirectSound, which drives it directly
$env:RECOMP_USB           = "1"   # emulated USB host controller with a pad on port 1 (XPP talks to it directly)
$env:RECOMP_KEYBOARD      = "1"   # keyboard drives that pad (map printed below); an XInput pad works too
# Only used by the CPU rasteriser (VEXX_GPU=cpu): helpers for its pixel fill.
$cpu = [Environment]::ProcessorCount
$env:RECOMP_RASTER_THREADS = [string][Math]::Max(2, $cpu - 1)
Write-Host ""
Write-Host "Default controls (change them in vexx_settings.ini: [keys], [mouse]; click the game window first so it has keyboard focus):"
Write-Host "  Enter = START      Backspace = BACK"
Write-Host "  Z = A   X = B   C = X   V = Y   Q = White   E = Black"
Write-Host "  1 = left trigger   3 = right trigger"
Write-Host "  WASD = left stick  IJKL = right stick  arrows = D-pad"
Write-Host "  Shift / Ctrl = left / right stick click"
Write-Host "  Mouse camera: set look=1 under [mouse]   F7 frees / grabs the mouse"
Write-Host "  F10 = graphics settings   F11 / Alt+Enter = fullscreen"
Write-Host ""
# Diagnostics: off for play, on with -Diag.
Remove-Item Env:RECOMP_KERNEL_LOG_BUDGET -ErrorAction SilentlyContinue # default: log the first 200 kernel calls
if ($Diag) {
    $env:RECOMP_WATCHDOG_SECS = "115" # one snapshot of where the game is -- then it ENDS the run
    $env:RECOMP_PROFILE       = "30"  # busiest functions on the game and GPU threads every 30 s
    $env:RECOMP_STUB_LOG      = "1"   # log calls into code that was never converted
    Write-Host "Diagnostics on: profiler every 30 s, run ends at $TimeoutSecs s." -ForegroundColor Yellow
} else {
    Remove-Item Env:RECOMP_WATCHDOG_SECS, Env:RECOMP_PROFILE, Env:RECOMP_STUB_LOG -ErrorAction SilentlyContinue
}

$out = Join-Path $rel "vexx_stdout.txt"
$err = Join-Path $rel "vexx_stderr.txt"
Write-Host "Starting Vexx (logs: $rel)..."
$p = Start-Process -FilePath $exe -WorkingDirectory $rel -PassThru `
        -RedirectStandardOutput $out -RedirectStandardError $err

if ($TimeoutSecs -gt 0) {
    if (-not $p.WaitForExit($TimeoutSecs * 1000)) {
        Write-Host "Still running after $TimeoutSecs s - stopping it." -ForegroundColor Yellow
        Stop-Process -Id $p.Id -Force
        $p.WaitForExit()
    }
} else {
    $p.WaitForExit()
}

Write-Host "Exit code: $($p.ExitCode)"
Write-Host "--- last lines of stderr ---"
Get-Content $err -Tail 40
