# Baut Auto-Mute und Auto-Mute Admin fuer Windows (64 Bit) und Linux (amd64)
# und packt sie als Doppelklick-Installer (.ts3_plugin).
#   .\build.ps1 -Sdk <Pfad zum TS3-Plugin-SDK>
param([Parameter(Mandatory = $true)][string]$Sdk)
$ErrorActionPreference = 'Stop'
$inc = (Resolve-Path (Join-Path $Sdk 'include')).Path
Set-Location $PSScriptRoot
$zig = (Get-Command zig -ErrorAction SilentlyContinue).Source
if (-not $zig) { $zig = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter zig.exe -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName }
if (-not $zig) { throw "Zig not found / nicht gefunden" }
$tar = "$env:SystemRoot\System32\tar.exe"

function Build-Plugin($source, $iniDir, $baseName, $outName) {
    $dir = "build\$baseName"
    New-Item -ItemType Directory -Force "$dir\plugins" | Out-Null
    $win = "${baseName}_win64.dll"
    $lin = "${baseName}_linux_amd64.so"
    & $zig cc -target x86_64-windows-gnu -shared -O2 -s -I $inc -o "$dir\plugins\$win" $source
    if ($LASTEXITCODE -ne 0) { throw "Windows build failed: $source" }
    # glibc 2.17: laeuft auf praktisch jedem aktuellen Debian/Ubuntu
    & $zig cc -target x86_64-linux-gnu.2.17 -shared -fPIC -O2 -s -I $inc -o "$dir\plugins\$lin" $source -lpthread
    if ($LASTEXITCODE -ne 0) { throw "Linux build failed: $source" }
    Get-ChildItem "$dir\plugins" -Include *.pdb, *.lib -Recurse | ForEach-Object { Remove-Item -LiteralPath $_.FullName }
    Copy-Item "$iniDir\package.ini" "$dir\package.ini" -Force
    Remove-Item $outName, "$outName.zip" -ErrorAction SilentlyContinue
    # tar.exe: schreibt / in die ZIP-Pfade, das braucht der TS3-Installer
    & $tar -a -c -f "$outName.zip" -C $dir package.ini "plugins/$win" "plugins/$lin"
    if ($LASTEXITCODE -ne 0) { throw "Packaging failed: $outName" }
    Move-Item "$outName.zip" $outName
    Write-Host "OK: $outName"
}

Build-Plugin "src\auto_mute.c"       "package"       "auto_mute"       "AutoMute.ts3_plugin"
Build-Plugin "src\auto_mute_admin.c" "package_admin" "auto_mute_admin" "AutoMuteAdmin.ts3_plugin"
