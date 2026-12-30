# Builds host\bin\BloodCalculator.exe with the installed MSVC Build Tools.
# Usage: .\host\build.ps1 [-Sdk <Microsoft.Web.WebView2 .nupkg or extracted folder>]
# The SDK is remembered in host\packages, so -Sdk is only needed once. Get the package
# from the Motorola curation/Artifactory NuGet repository:
# https://confluence.mot-solutions.com/spaces/ARTIFACT/pages/1225147372/Curation
param([string]$Sdk = $env:WEBVIEW2_SDK)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$packages = Join-Path $PSScriptRoot 'packages\webview2'
$bin = Join-Path $PSScriptRoot 'bin'
$obj = Join-Path $bin 'obj'
New-Item -ItemType Directory -Force $obj | Out-Null

function Invoke-Tool([string]$tool, [string[]]$arguments) {
    & $tool @arguments
    if ($LASTEXITCODE -ne 0) { throw "$tool failed with exit code $LASTEXITCODE." }
}

# WebView2 SDK
if ($Sdk) {
    $Sdk = (Resolve-Path $Sdk).Path
    if ($Sdk -ne $packages) {
        if (Test-Path $packages) { Remove-Item $packages -Recurse -Force }
        if (Test-Path $Sdk -PathType Leaf) {
            Add-Type -AssemblyName System.IO.Compression.FileSystem
            [System.IO.Compression.ZipFile]::ExtractToDirectory($Sdk, $packages)
        } else {
            if (-not (Test-Path (Join-Path $Sdk 'build\native'))) { throw "'$Sdk' is not an extracted WebView2 SDK." }
            New-Item -ItemType Directory -Force $packages | Out-Null
            Copy-Item (Join-Path $Sdk '*') $packages -Recurse -Force
        }
    }
}
$Sdk = $packages
$include = Join-Path $Sdk 'build\native\include'
$loader = Join-Path $Sdk 'build\native\x64\WebView2LoaderStatic.lib'
if (-not (Test-Path (Join-Path $include 'WebView2.h')) -or -not (Test-Path $loader)) {
    throw "WebView2 SDK not found in '$Sdk'. Pass -Sdk <path to Microsoft.Web.WebView2 .nupkg> (see the top of host\build.ps1)."
}

# MSVC environment
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC x64 build tools were not found.' }
$setup = & $env:ComSpec /c "call `"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set"
if ($LASTEXITCODE -ne 0) { throw 'vcvars64.bat failed.' }
foreach ($line in $setup) {
    if ($line -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
}

# Blood bridge
$blood = (Get-Command blood -ErrorAction SilentlyContinue).Source
if (-not $blood) { $blood = Join-Path $env:LOCALAPPDATA 'Programs\Blood\bin\blood.exe' }
if (-not (Test-Path $blood)) { throw 'blood was not found on PATH or in %LOCALAPPDATA%\Programs\Blood\bin.' }
Push-Location $root
try {
    Invoke-Tool $blood @('build', 'blood_calculator.bridge.main', '-o', (Join-Path $obj 'calc-bridge.exe'))
} finally { Pop-Location }

# Payload embedded in the host
$runtime = Get-ChildItem (Join-Path $env:VCToolsRedistDir 'x64\Microsoft.VC*.CRT\vcruntime140.dll') | Select-Object -First 1
if (-not $runtime) { throw 'vcruntime140.dll was not found in the Visual C++ redistributable folder.' }
Copy-Item $runtime.FullName $obj -Force
Copy-Item (Join-Path $root 'ui\index.html') $obj -Force

$output = Join-Path $bin 'BloodCalculator.exe'
Push-Location $PSScriptRoot
try {
    Invoke-Tool 'rc.exe' @('/nologo', '/i', $obj, '/fo', "$obj\host.res", 'host.rc')
    Invoke-Tool 'cl.exe' @('/nologo', '/std:c++17', '/utf-8', '/EHsc', '/O2', '/MT', '/W4', '/DUNICODE', '/D_UNICODE',
        "/I$include", "/Fo$obj\main.obj", "/Fe$output", 'main.cpp', "$obj\host.res",
        '/link', '/SUBSYSTEM:WINDOWS', '/MANIFEST:NO', $loader,
        'user32.lib', 'gdi32.lib', 'ole32.lib', 'shell32.lib', 'advapi32.lib', 'bcrypt.lib', 'ws2_32.lib', 'version.lib')
} finally { Pop-Location }
Write-Host "Built $output"
