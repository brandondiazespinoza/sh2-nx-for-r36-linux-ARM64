param(
    [string]$ExePath = ""
)

$ErrorActionPreference = "Stop"

$BuilderDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RootDir    = Split-Path -Parent $BuilderDir
$OutDir     = Join-Path $RootDir "GAME_FILE"
$OutBin     = Join-Path $OutDir "sh2_recomp.so"

Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host "  Silent Hill 2 - sh2_recomp.so Generator (Windows)" -ForegroundColor Cyan
Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host ""

# 1. Select sh2pc.exe file
if (-not $ExePath) {
    Write-Host "Selecciona tu archivo sh2pc.exe en la ventana que se abrira..." -ForegroundColor Yellow
    Add-Type -AssemblyName System.Windows.Forms
    $dlg = New-Object System.Windows.Forms.OpenFileDialog
    $dlg.Title = "Selecciona tu archivo sh2pc.exe de Silent Hill 2"
    $dlg.Filter = "Silent Hill 2 Executable (sh2pc.exe;*.exe)|sh2pc.exe;*.exe|All files (*.*)|*.*"
    $dlg.CheckFileExists = $true
    if ($dlg.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) {
        Write-Host "Cancelado por el usuario." -ForegroundColor Red
        exit 1
    }
    $ExePath = $dlg.FileName
}

if (-not (Test-Path $ExePath -PathType Leaf)) {
    Write-Host "ERROR: No se encontro el archivo: $ExePath" -ForegroundColor Red
    exit 1
}

# 2. Portable tools in %LOCALAPPDATA%\sh2-builder-tools
$CacheRoot = Join-Path $env:LOCALAPPDATA "sh2-builder-tools"
New-Item -ItemType Directory -Path $CacheRoot -Force | Out-Null

$ZigExe = $null
foreach ($cz in @(
    (Join-Path $CacheRoot "zig-0.15.2\zig.exe"),
    (Join-Path $CacheRoot "zig-x86_64-windows-0.15.2\zig.exe")
)) {
    if (Test-Path $cz) { $ZigExe = $cz; break }
}
if (-not $ZigExe) {
    $cmdZig = Get-Command zig -ErrorAction SilentlyContinue
    if ($cmdZig) { $ZigExe = $cmdZig.Source }
}
if (-not $ZigExe) {
    $zigZip = Join-Path $CacheRoot "zig-win.zip"
    $zigUrl = "https://ziglang.org/download/0.15.2/zig-x86_64-windows-0.15.2.zip"
    Write-Host "Descargando compilador portable Zig 0.15.2 (~50 MB, solo la primera vez)..." -ForegroundColor Yellow
    Invoke-WebRequest -Uri $zigUrl -OutFile $zigZip -UseBasicParsing
    Expand-Archive -Path $zigZip -DestinationPath $CacheRoot -Force
    Remove-Item $zigZip -Force
    $ZigExe = (Get-ChildItem $CacheRoot -Recurse -Filter "zig.exe" | Select-Object -First 1).FullName
}
if (-not $ZigExe -or -not (Test-Path $ZigExe)) {
    throw "No se pudo preparar zig.exe"
}

$PyDir = Join-Path $CacheRoot "py312"
$PyExe = Join-Path $PyDir "python.exe"
$CapstoneDir = Join-Path $PyDir "capstone"
if (-not (Test-Path $PyExe)) {
    $pyZip = Join-Path $CacheRoot "py312-embed.zip"
    $pyUrl = "https://www.python.org/ftp/python/3.12.8/python-3.12.8-embed-amd64.zip"
    Write-Host "Descargando Python portable (~10 MB, solo la primera vez)..." -ForegroundColor Yellow
    Invoke-WebRequest -Uri $pyUrl -OutFile $pyZip -UseBasicParsing
    Expand-Archive -Path $pyZip -DestinationPath $PyDir -Force
    Remove-Item $pyZip -Force
}
$pthFile = Join-Path $PyDir "python312._pth"
if (Test-Path $pthFile) {
    $pth = Get-Content $pthFile -Raw
    if ($pth -match "#import site") {
        $pth = $pth -replace "#import site", "import site"
        Set-Content -Path $pthFile -Value $pth -Encoding ASCII
    }
}
if (-not (Test-Path $CapstoneDir)) {
    $whlZip = Join-Path $CacheRoot "capstone.zip"
    Write-Host "Descargando libreria Capstone (~1.5 MB, solo la primera vez)..." -ForegroundColor Yellow
    $meta = Invoke-RestMethod "https://pypi.org/pypi/capstone/5.0.9/json"
    $whlUrl = ($meta.urls | Where-Object { $_.filename -like "*win_amd64.whl" } | Select-Object -First 1).url
    if (-not $whlUrl) { throw "No se encontro wheel win_amd64 de capstone en PyPI." }
    Invoke-WebRequest -Uri $whlUrl -OutFile $whlZip -UseBasicParsing
    Expand-Archive -Path $whlZip -DestinationPath $PyDir -Force
    Remove-Item $whlZip -Force
}

# 3. Generate sh2_recomp.so using temp work directory, output only to GAME_FILE\sh2_recomp.so
$WorkDir = Join-Path $env:TEMP ("sh2-bin-work-" + [guid]::NewGuid().ToString("N").Substring(0, 8))
try {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
    Write-Host "Archivo seleccionado: $ExePath" -ForegroundColor Gray
    Write-Host ""
    & $PyExe (Join-Path $BuilderDir "generate_bin.py") $ZigExe $ExePath $WorkDir $OutBin
    if ($LASTEXITCODE -ne 0) {
        throw "Fallo la generacion de sh2_recomp.so (codigo $LASTEXITCODE)."
    }
}
finally {
    if (Test-Path $WorkDir) {
        Remove-Item $WorkDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

Write-Host ""
Write-Host "==========================================================" -ForegroundColor Green
Write-Host "  LISTO! Se genero unicamente:" -ForegroundColor Green
Write-Host "  $OutBin" -ForegroundColor Green
Write-Host "==========================================================" -ForegroundColor Green
