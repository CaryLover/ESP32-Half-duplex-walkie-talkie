[CmdletBinding()]
param(
    [string]$SdkRoot = (Join-Path $PSScriptRoot '..\esp-idf-v6.1.1'),
    [string]$ToolsRoot = (Join-Path $PSScriptRoot '..\esp-idf-tools-v6.1.1')
)

$ErrorActionPreference = 'Stop'
$SdkRoot = (Resolve-Path -LiteralPath $SdkRoot).Path
$ToolsRoot = (Resolve-Path -LiteralPath $ToolsRoot).Path
$pythonEnv = Join-Path $ToolsRoot 'python_env\idf6.1_py3.15_env'
$python = Join-Path $pythonEnv 'Scripts\python.exe'
$idf = Join-Path $SdkRoot 'tools\idf.py'
$idfTools = Join-Path $SdkRoot 'tools\idf_tools.py'

$settings = @{
    IDF_PATH = $SdkRoot
    IDF_TOOLS_PATH = $ToolsRoot
    IDF_PYTHON_ENV_PATH = $pythonEnv
    ESP_IDF_VERSION = '6.1.1'
    IDF_TARGET = 'esp32c3'
    PYTHONUTF8 = '1'
}
$previous = @{}
try {
    foreach ($name in $settings.Keys) {
        $previous[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
        [Environment]::SetEnvironmentVariable($name, $settings[$name], 'Process')
    }
    $exports = & $python $idfTools export --format key-value
    if ($LASTEXITCODE -ne 0) { throw 'Could not load the ESP-IDF tool environment.' }
    foreach ($line in $exports) {
        if ($line -match '^([A-Za-z_][A-Za-z0-9_]*)=(.*)$') {
            $name = $Matches[1]
            $value = $Matches[2].Replace('%PATH%', $env:Path)
            if (!$previous.ContainsKey($name)) {
                $previous[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
            }
            [Environment]::SetEnvironmentVariable($name, $value, 'Process')
        }
    }
    & $python $idf -C $PSScriptRoot --no-ccache build
    if ($LASTEXITCODE -ne 0) { throw "FoloToy build failed with exit code $LASTEXITCODE." }
    $image = Join-Path $PSScriptRoot 'build\passport_walkie.bin'
    if (!(Test-Path -LiteralPath $image -PathType Leaf)) { throw 'The application image was not generated.' }
    Write-Output "Application image: $image"
    Write-Output "SHA-256: $((Get-FileHash -LiteralPath $image -Algorithm SHA256).Hash)"
} finally {
    foreach ($name in $previous.Keys) {
        [Environment]::SetEnvironmentVariable($name, $previous[$name], 'Process')
    }
}
