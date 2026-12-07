param(
    [string]$Version = "v5.0.0",
    [switch]$PublishRelease
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $root "out\build\x64-Release-Static"
$distDir = Join-Path $root "out\release\$Version"

Write-Host "=== 1. Compilando remote_noob.exe e remote_noob_admin.exe (x64-Release-Static) ===" -ForegroundColor Cyan
cmd /v:on /c "call `"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat`" && set `"PATH=C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;!PATH!`" && cmake --build `"$buildDir`" --target remote_noob remote_noob_admin"
if ($LASTEXITCODE -ne 0) { throw "Falha ao compilar binarios C++" }

Write-Host "=== 2. Compilando RemoteNoob_Setup.exe (.NET 4.8) ===" -ForegroundColor Cyan
dotnet build (Join-Path $root "installer\RemoteNoobInstaller.csproj") -c Release
if ($LASTEXITCODE -ne 0) { throw "Falha ao compilar Instalador" }

New-Item -ItemType Directory -Force -Path $distDir | Out-Null
Copy-Item (Join-Path $buildDir "remote_noob.exe") (Join-Path $distDir "remote_noob.exe") -Force
Copy-Item (Join-Path $buildDir "remote_noob_admin.exe") (Join-Path $distDir "remote_noob_admin.exe") -Force
Copy-Item (Join-Path $root "installer\bin\Release\net48\RemoteNoob_Setup.exe") (Join-Path $distDir "RemoteNoob_Setup.exe") -Force

Write-Host "=== Artefatos prontos em: $distDir ===" -ForegroundColor Green
Get-ChildItem $distDir | Select-Object Name, Length | Format-Table -AutoSize

if ($PublishRelease) {
    Write-Host "=== 3. Publicando Release $Version no GitHub ===" -ForegroundColor Cyan
    gh release create $Version `
        (Join-Path $distDir "RemoteNoob_Setup.exe") `
        (Join-Path $distDir "remote_noob.exe") `
        (Join-Path $distDir "remote_noob_admin.exe") `
        --title "Remote Noob Pro $Version" `
        --notes "Release oficial $Version: 60 FPS Async + Reorder RTP + Mouse Game 3D + Clipboard Universal Silencioso + Explorador de Arquivos Pro + Instalador RemoteNoob_Setup.exe"
}
