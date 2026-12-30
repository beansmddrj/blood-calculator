# Builds the standalone calculator and launches it.
# Usage: .\start.ps1 [-Sdk <WebView2 .nupkg or folder>] [-NoRun]
param([string]$Sdk = $env:WEBVIEW2_SDK, [switch]$NoRun)

$ErrorActionPreference = 'Stop'
& (Join-Path $PSScriptRoot 'host\build.ps1') -Sdk $Sdk
if (-not $NoRun) { Start-Process (Join-Path $PSScriptRoot 'host\bin\BloodCalculator.exe') }
