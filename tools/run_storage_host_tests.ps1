[CmdletBinding()]
param(
    [string]$LogDirectory = "",
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$repoRoot = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $repoRoot

$toolPath = "C:\msys64\mingw64\bin"
if ((Test-Path -LiteralPath $toolPath) -and
    -not ($env:Path -split ';' | Where-Object { $_ -ieq $toolPath })) {
    $env:Path = "$toolPath;$env:Path"
}
$gcc = (Get-Command gcc.exe -ErrorAction SilentlyContinue).Source
$gxx = (Get-Command g++.exe -ErrorAction SilentlyContinue).Source
if (-not $gcc -or -not $gxx) {
    throw "gcc.exe/g++.exe not found; install MinGW-w64 or add it to PATH."
}

$outputRoot = Join-Path $repoRoot ".output\storage-host-tests"
$buildRoot = Join-Path $outputRoot "build"
$mountRoot = ".output/storage-host-tests/root"
$logs = if ($LogDirectory) {
    if ([System.IO.Path]::IsPathRooted($LogDirectory)) {
        $LogDirectory
    } else {
        Join-Path $repoRoot $LogDirectory
    }
} else {
    Join-Path $outputRoot "logs"
}
New-Item -ItemType Directory -Force -Path $buildRoot, $logs, (Join-Path $repoRoot $mountRoot) | Out-Null

$cjsonRoot = Join-Path $repoRoot "managed_components\espressif__cjson\cJSON"
$cjsonSource = Join-Path $cjsonRoot "cJSON.c"
if (-not (Test-Path -LiteralPath $cjsonSource)) {
    throw "Missing cJSON source: $cjsonSource"
}

function Invoke-Logged {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [AllowEmptyCollection()][string[]]$Arguments = @(),
        [Parameter(Mandatory = $true)][string]$LogPath,
        [switch]$Append
    )
    $commandLine = "> $FilePath " + ($Arguments -join " ")
    $oldPreference = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $output = @(& $FilePath @Arguments 2>&1)
    $exitCode = $LASTEXITCODE
    $ErrorActionPreference = $oldPreference
    $lines = @($commandLine) + @($output | ForEach-Object { "$_" })
    if ($Append) {
        Add-Content -LiteralPath $LogPath -Value $lines -Encoding UTF8
    } else {
        Set-Content -LiteralPath $LogPath -Value $lines -Encoding UTF8
    }
    $lines | ForEach-Object { Write-Host $_ }
    if ($exitCode -ne 0) {
        throw "Command failed with exit code ${exitCode}: $commandLine"
    }
}

$cjsonObject = Join-Path $buildRoot "cJSON.o"
$policyExe = Join-Path $buildRoot "test_storage_policy.exe"
$hostExe = Join-Path $buildRoot "test_storage_host.exe"
$rotateExe = Join-Path $buildRoot "test_epd_fb_rotate.exe"
$buildLog = Join-Path $logs "build.log"

if (-not $SkipBuild) {
    $cjsonArgs = @(
        "-std=c11", "-O2", "-c", "managed_components/espressif__cjson/cJSON/cJSON.c",
        "-I", "managed_components/espressif__cjson/cJSON", "-o", $cjsonObject
    )
    Invoke-Logged -FilePath $gcc -Arguments $cjsonArgs -LogPath $buildLog

    $policyArgs = @(
        "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I", "main", "-I", "components/epd_frame/include", "-I", "tools/host_storage/include",
        "-I", "managed_components/espressif__cjson/cJSON",
        "-include", "tools/host_storage/compat.h",
        "tools/test_storage_policy.cpp", "main/storage_name.cpp",
        "main/storage_reset_policy.cpp", "main/widget_format.cpp",
        "main/template_payload.cpp", "main/weather_policy.cpp", $cjsonObject,
        "-static", "-o", $policyExe
    )
    Invoke-Logged -FilePath $gxx -Arguments $policyArgs -LogPath $buildLog -Append

    $hostArgs = @(
        "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-DLUMEN_STORAGE_HOST_TEST=1",
        "-I", "main", "-I", "components/epd_frame/include", "-I", "components/ota/include",
        "-I", "tools/host_storage", "-I", "tools/host_storage/include",
        "-I", "managed_components/espressif__cjson/cJSON",
        "-include", "tools/host_storage/compat.h",
        "-include", "tools/host_storage/default_mount.h",
        "tools/test_storage_host.cpp", "main/board_sd.cpp", "main/playlist.cpp",
        "main/display_reference.cpp", "main/embedded_frame.cpp", "main/reset_marker.cpp",
        "main/storage_name.cpp", "main/storage_reset_policy.cpp",
        "main/widget.cpp", "main/widget_format.cpp", "main/template_payload.cpp",
        "main/weather_policy.cpp", "tools/host_storage/shim.cpp",
        "tools/host_storage/host_fs.cpp", $cjsonObject,
        "-static", "-o", $hostExe
    )
    Invoke-Logged -FilePath $gxx -Arguments $hostArgs -LogPath $buildLog -Append

    $rotateArgs = @(
        "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I", "components/epd_fb/include",
        "tools/test_epd_fb_rotate.cpp",
        "-static", "-o", $rotateExe
    )
    Invoke-Logged -FilePath $gxx -Arguments $rotateArgs -LogPath $buildLog -Append
} elseif (-not (Test-Path -LiteralPath $policyExe) -or
          -not (Test-Path -LiteralPath $hostExe) -or
          -not (Test-Path -LiteralPath $rotateExe)) {
    throw "-SkipBuild requires existing test binaries in $buildRoot"
}

$policyLog = Join-Path $logs "policy-tests.log"
$hostLog = Join-Path $logs "host-fault-injection.log"
$rotateLog = Join-Path $logs "epd-fb-rotate.log"
Invoke-Logged -FilePath $policyExe -Arguments @() -LogPath $policyLog
Invoke-Logged -FilePath $hostExe -Arguments @($mountRoot) -LogPath $hostLog
Invoke-Logged -FilePath $rotateExe -Arguments @() -LogPath $rotateLog

Write-Host "Logs: $logs"
