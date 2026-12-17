Set-Location -LiteralPath (Join-Path $PSScriptRoot "xboxrecomp")

function Step([string]$name, [scriptblock]$cmd) {
    Write-Host "=== $name ===" -ForegroundColor Cyan
    & $cmd
    if ($LASTEXITCODE -ne 0) { Write-Host "$name failed (exit $LASTEXITCODE)." -ForegroundColor Red; exit 1 }
}

Step "Parse XBE" { py -3 -m tools.xbe_parser game_files/default.xbe --json game_files/mygame_analysis.json }

# No --text-only: Vexx keeps real code in its XDK library sections (D3D, XGRPH,
# DSOUND, XMV, XPP, DOLBY). Scanning only .text left their startup initializers
# unconverted, and the game crashed on the garbage they should have set up.
# .data/.rdata are still treated as data. Add --force to ignore a cached result.
# vexx_seeds.json: hand-found function entries the detector missed (see the notes
# in the file). --force: the disassembly cache keys on the seed file's name,
# not its contents, so without it an edited seed list would be ignored.
Step "Disassemble" { py -3 -m tools.disasm game_files/default.xbe --seed-functions game_files/vexx_seeds.json --force -v }

Step "Identify functions" { py -3 -m tools.func_id game_files/default.xbe -v }
Step "ABI analysis"       { py -3 -m tools.abi_analysis game_files/default.xbe -v }

# --gen-dir writes straight into the game project that 03 builds. Without it the
# output lands in xboxrecomp\src\game\recomp\gen and the build uses stale code.
# --exclude-manual reads vexx/src/recomp_manual.c: functions it defines by hand
# are not generated, and its sub_X_enter hooks get called from the generated code.
Step "Recompile to C" { py -3 -m tools.recomp game_files/default.xbe --all --split 250 --gen-dir ../vexx/src/recomp/gen --exclude-manual ../vexx/src/recomp_manual.c }

Write-Host "Done. Now run '03 build the exe.ps1'." -ForegroundColor Green
