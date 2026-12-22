Set-Location -LiteralPath (Join-Path $PSScriptRoot "xboxrecomp")

function Step([string]$name, [scriptblock]$cmd) {
    Write-Host "=== $name ===" -ForegroundColor Cyan
    & $cmd
    if ($LASTEXITCODE -ne 0) { Write-Host "$name failed (exit $LASTEXITCODE)." -ForegroundColor Red; exit 1 }
}

# The disassembler needs the capstone module, which the newest Python on the
# machine may not have: take the first installed one that does.
$PyVer = $null
foreach ($v in @("-3", "-3.14", "-3.13", "-3.12", "-3.11", "-3.10")) {
    & cmd /c "py $v -c ""import capstone"" >nul 2>nul"
    if ($LASTEXITCODE -eq 0) { $PyVer = $v; break }
}
if (-not $PyVer) {
    Write-Host "No installed Python has the capstone module. Run: py -3 -m pip install capstone" -ForegroundColor Red
    exit 1
}
Write-Host "Using py $PyVer"

# The generated code that is there now may be the only copy known to work.
$Gen = Join-Path $PSScriptRoot "vexx\src\recomp\gen"
if (Test-Path -LiteralPath $Gen) {
    $Old = "$Gen-" + (Get-Date -Format "yyyyMMdd-HHmmss")
    Copy-Item -LiteralPath $Gen -Destination $Old -Recurse
    Write-Host "Kept the present generated code as $Old"
}

Step "Parse XBE" { py $PyVer -m tools.xbe_parser game_files/default.xbe --json game_files/mygame_analysis.json }

# No --text-only: Vexx keeps real code in its XDK library sections (D3D, XGRPH,
# DSOUND, XMV, XPP, DOLBY). Scanning only .text left their startup initializers
# unconverted, and the game crashed on the garbage they should have set up.
# .data/.rdata are still treated as data. Add --force to ignore a cached result.
# vexx_seeds.json: hand-found function entries the detector missed (see the notes
# in the file). --force: the disassembly cache keys on the seed file's name,
# not its contents, so without it an edited seed list would be ignored.
Step "Disassemble" { py $PyVer -m tools.disasm game_files/default.xbe --seed-functions game_files/vexx_seeds.json --force -v }

Step "Identify functions" { py $PyVer -m tools.func_id game_files/default.xbe -v }
Step "ABI analysis"       { py $PyVer -m tools.abi_analysis game_files/default.xbe -v }

# --gen-dir writes straight into the game project that 03 builds. Without it the
# output lands in xboxrecomp\src\game\recomp\gen and the build uses stale code.
# --exclude-manual reads vexx/src/recomp_manual.c: functions it defines by hand
# are not generated, and its sub_X_enter hooks get called from the generated code.
Step "Recompile to C" { py $PyVer -m tools.recomp game_files/default.xbe --all --split 250 --gen-dir ../vexx/src/recomp/gen --exclude-manual ../vexx/src/recomp_manual.c }

# The same code with the x87 stack in locals and other savings, in gen_opt/,
# which the build uses when it is there.
Step "Optimise the C" { py $PyVer (Join-Path $PSScriptRoot "tools\optimize_gen.py") }

Write-Host "Done. Now run '03 build the exe.ps1'." -ForegroundColor Green
