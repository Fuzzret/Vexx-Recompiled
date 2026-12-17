Set-Location -LiteralPath (Join-Path $PSScriptRoot "vexx")
cmake -S . -B build
if ($LASTEXITCODE -ne 0) { Write-Host "CMake configure failed." -ForegroundColor Red; exit 1 }
cmake --build build --config Release
if ($LASTEXITCODE -ne 0) { Write-Host "Build failed." -ForegroundColor Red; exit 1 }
Write-Host "Build finished. Run '04 run the game.ps1' to start it." -ForegroundColor Green
