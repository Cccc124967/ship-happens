#requires -Version 7.2
[CmdletBinding()]
param(
    [string]$ServerUrl = 'http://127.0.0.1:8080',
    [switch]$FFmpeg,
    [string]$FFmpegRoot = (Join-Path $PSScriptRoot 'third_party/ffmpeg'),
    [string]$UpdateRepository = ''
)

$ErrorActionPreference = 'Stop'
$build = Join-Path $PSScriptRoot 'build'
$enabled = if ($FFmpeg) { 'ON' } else { 'OFF' }
cmake -S $PSScriptRoot -B $build -G 'Visual Studio 18 2026' -A x64 `
    "-DSHIP_SERVER_URL:STRING=$ServerUrl" "-DRELAY_ENABLE_FFMPEG:BOOL=$enabled" `
    "-DRELAY_FFMPEG_ROOT:PATH=$FFmpegRoot" "-DRELAY_GITHUB_REPOSITORY:STRING=$UpdateRepository"
if ($LASTEXITCODE) { throw 'CMake 配置失败' }
cmake --build $build --config Release --target relay_bin --parallel 6
if ($LASTEXITCODE) { throw '普通版构建失败' }
Write-Host (Join-Path $PSScriptRoot 'bin/FileStationDesktop.exe')
