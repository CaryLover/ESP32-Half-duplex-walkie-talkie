param(
    [string]$Output = (Join-Path $PSScriptRoot 'dist')
)

$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    python -m PyInstaller --noconfirm --windowed --onefile --name Talker `
        --paths ../Nationwide --collect-data _sounddevice_data --icon (Join-Path $PSScriptRoot 'talker.ico') `
        --distpath $Output --workpath build --specpath build talker.py
    if ($LASTEXITCODE -ne 0) {
        throw "PyInstaller exited with code $LASTEXITCODE"
    }
} finally {
    Pop-Location
}
