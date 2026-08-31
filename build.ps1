[CmdletBinding()]
param(
    [string]$GameExe = '',
    [ValidateSet('Release','Debug')][string]$Configuration = 'Release'
)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $configure = @('-S', '.', '-B', 'build', '-A', 'x64', "-DETS2_EXECUTABLE=$GameExe")
    & cmake @configure
    if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed' }
    & cmake --build build --config $Configuration --parallel
    if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
    & ctest --test-dir build -C $Configuration --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw 'Tests failed' }
} finally {
    Pop-Location
}
