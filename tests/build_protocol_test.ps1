# Build the PoolClient protocol test (no CUDA needed).
$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$vcvars = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($vsPath) { $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat" }
    }
}
if (-not (Test-Path $vcvars)) {
    throw "vcvars64.bat not found; install the MSVC C++ build tools"
}
New-Item -ItemType Directory -Force (Join-Path $root "build") | Out-Null
New-Item -ItemType Directory -Force (Join-Path $root "build\pc") | Out-Null

$sources = @(
    "tests\test_pool_client.cpp",
    "Pool\LanHubCrypto.cpp",
    "Pool\LanHubJson.cpp",
    "Pool\LanHubHttp.cpp",
    "Pool\PoolClient.cpp",
    "Pool\Logger.cpp",
    "Pool\PoolConfig.cpp",
    "Base58.cpp",
    "Bech32.cpp",
    "SECP256K1.cpp",
    "Int.cpp",
    "IntMod.cpp",
    "IntGroup.cpp",
    "Point.cpp",
    "Random.cpp",
    "Timer.cpp",
    "hash\sha256.cpp",
    "hash\sha256_sse.cpp",
    "hash\ripemd160.cpp",
    "hash\ripemd160_sse.cpp"
) -join " "

$cl = "cl /nologo /EHsc /std:c++17 /O2 /DWIN64 /DWIN32 /D_CRT_SECURE_NO_WARNINGS /I. /Fo:build\pc\ /Fe:build\test_pool_client.exe $sources bcrypt.lib advapi32.lib winhttp.lib"
cmd /c "call `"$vcvars`" >nul && cd /d `"$root`" && $cl"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "built build\test_pool_client.exe"
