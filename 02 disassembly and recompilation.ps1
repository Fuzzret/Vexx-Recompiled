$Toolkit = Join-Path $PSScriptRoot "xboxrecomp"
$Xbe     = Join-Path $Toolkit "game_files\default.xbe"
$Seeds   = Join-Path $PSScriptRoot "installer\vexx_seeds.json"
$Manual  = Join-Path $PSScriptRoot "vexx\src\recomp_manual.c"
if (-not (Test-Path -LiteralPath $Xbe)) {
    Write-Host "Not found: $Xbe. Put your game files in xboxrecomp\game_files first." -ForegroundColor Red
    exit 1
}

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

# The translator is XboxRecomp v0.16.0 plus our patch, the same one the
# installer carries, and not the v0.19.0 in xboxrecomp\ that the runtime comes
# from: v0.19's output is untested with Vexx and MSVC gets stuck on it. It is
# taken from the history of the xboxrecomp clone into a folder of its own, and
# made again when the commit or the patch changes.
$Commit     = "f0f8a461496a4f23d9b0aeaa284b8d70ba7ab82b"
$Patch      = Join-Path $PSScriptRoot "patches\xboxrecomp-translator-v0.16.patch"
$Translator = Join-Path $PSScriptRoot "translator-v0.16"
$Stamp      = Join-Path $Translator "stamp.txt"
$Want       = "$Commit " + (Get-FileHash -LiteralPath $Patch -Algorithm SHA256).Hash
$Have = ""
if (Test-Path -LiteralPath $Stamp) { $Have = (Get-Content -LiteralPath $Stamp -Raw).Trim() }
if ($Have -ne $Want) {
    if (Test-Path -LiteralPath $Translator) { Remove-Item -LiteralPath $Translator -Recurse -Force -ErrorAction Stop }
    New-Item -ItemType Directory -Path $Translator | Out-Null
    $Tar = Join-Path $Translator "tools.tar"
    Step "Get the v0.16 translator" { git -c core.autocrlf=false -C $Toolkit archive -o $Tar $Commit tools templates }
    Step "Unpack it" { & "$env:SystemRoot\System32\tar.exe" -xf $Tar -C $Translator }
    Remove-Item -LiteralPath $Tar
    # A repository of its own, or git apply would look at the one around it.
    Step "Prepare it" { git -C $Translator init -q }
    Step "Patch it" { git -C $Translator apply --ignore-whitespace --whitespace=nowarn $Patch }
    Set-Content -LiteralPath $Stamp -Value $Want -Encoding ascii
}
Set-Location -LiteralPath $Translator

# The generated code that is there now may be the only copy known to work.
$Gen = Join-Path $PSScriptRoot "vexx\src\recomp\gen"
if (Test-Path -LiteralPath $Gen) {
    $Old = "$Gen-" + (Get-Date -Format "yyyyMMdd-HHmmss")
    Copy-Item -LiteralPath $Gen -Destination $Old -Recurse
    Write-Host "Kept the present generated code as $Old"
}

Step "Parse XBE" { py $PyVer -m tools.xbe_parser $Xbe --json analysis.json }

# No --text-only: Vexx keeps real code in its XDK library sections (D3D, XGRPH,
# DSOUND, XMV, XPP, DOLBY). Scanning only .text left their startup initializers
# unconverted, and the game crashed on the garbage they should have set up.
# .data/.rdata are still treated as data. Add --force to ignore a cached result.
# vexx_seeds.json: hand-found function entries the detector missed (see the notes
# in the file). --force: the disassembly cache keys on the seed file's name,
# not its contents, so without it an edited seed list would be ignored.
Step "Disassemble" { py $PyVer -m tools.disasm $Xbe --analysis-json analysis.json --seed-functions $Seeds --force -v }

Step "Identify functions" { py $PyVer -m tools.func_id $Xbe -v }
Step "ABI analysis"       { py $PyVer -m tools.abi_analysis $Xbe -v }

# --gen-dir writes straight into the game project that 03 builds. Without it the
# output lands in translator-v0.16\src\game\recomp\gen and the build uses stale code.
# --exclude-manual reads vexx/src/recomp_manual.c: functions it defines by hand
# are not generated, and its sub_X_enter hooks get called from the generated code.
Step "Recompile to C" { py $PyVer -m tools.recomp $Xbe --all --split 250 --gen-dir $Gen --exclude-manual $Manual }

# The same code with the x87 stack in locals and other savings, in gen_opt/,
# which the build uses when it is there.
Step "Optimise the C" { py $PyVer (Join-Path $PSScriptRoot "tools\optimize_gen.py") }

Write-Host "Done. Now run '03 build the exe.ps1'." -ForegroundColor Green
