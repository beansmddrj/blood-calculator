# Builds the Blood bridge and serves the calculator GUI on http://localhost:<Port>/.
# Usage: .\ui\start.ps1 [-Port 8723] [-NoBrowser]    (Ctrl+C stops it)
param(
    [int]$Port = 8723,
    [switch]$NoBrowser
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$exe = Join-Path $PSScriptRoot 'bin\calc-bridge.exe'
$page = Join-Path $PSScriptRoot 'index.html'
$utf8 = New-Object System.Text.UTF8Encoding $false

$blood = (Get-Command blood -ErrorAction SilentlyContinue).Source
if (-not $blood) { $blood = Join-Path $env:LOCALAPPDATA 'Programs\Blood\bin\blood.exe' }
if (-not (Test-Path $blood)) { throw 'blood was not found on PATH or in %LOCALAPPDATA%\Programs\Blood\bin.' }

# Claim the port first: a second copy would otherwise fail while rebuilding the running exe.
$listener = New-Object System.Net.HttpListener
$listener.Prefixes.Add("http://localhost:$Port/")
try { $listener.Start() } catch { throw "Port $Port is unavailable. Try -Port <other>. $($_.Exception.Message)" }

$script:engine = $null

function Send-Engine([string]$command) {
    # Bytes go to the base stream so no BOM or console code page is involved.
    $bytes = [System.Text.Encoding]::UTF8.GetBytes("$command`n")
    $script:engine.StandardInput.BaseStream.Write($bytes, 0, $bytes.Length)
    $script:engine.StandardInput.BaseStream.Flush()
    $reply = $script:engine.StandardOutput.ReadLine()
    if ($null -eq $reply) { throw 'The Blood engine exited.' }
    $reply
}

function Start-Engine {
    $info = New-Object System.Diagnostics.ProcessStartInfo $exe
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardInput = $true
    $info.RedirectStandardOutput = $true
    $info.StandardOutputEncoding = $utf8
    $script:engine = [System.Diagnostics.Process]::Start($info)
    # Absorbs any preamble .NET may have written to the pipe.
    $null = Send-Engine 'reset'
}

function Write-Response($response, [int]$status, [string]$type, [string]$text) {
    $bytes = $utf8.GetBytes($text)
    $response.StatusCode = $status
    $response.ContentType = "$type; charset=utf-8"
    $response.Headers.Add('Cache-Control', 'no-store')
    $response.ContentLength64 = $bytes.Length
    $response.OutputStream.Write($bytes, 0, $bytes.Length)
    $response.Close()
}

try {
    Push-Location $root
    try {
        & $blood build blood_calculator.bridge.main -o $exe
        if ($LASTEXITCODE -ne 0) { throw 'blood build failed.' }
    } finally { Pop-Location }
    Start-Engine

    $url = "http://localhost:$Port/"
    Write-Host "Calculator running at $url (Ctrl+C to stop)"
    if (-not $NoBrowser) { Start-Process $url }

    while ($listener.IsListening) {
        $pending = $listener.GetContextAsync()
        # Polling keeps Ctrl+C responsive.
        while (-not $pending.Wait(200)) { }
        $context = $pending.Result
        $request = $context.Request
        $response = $context.Response
        try {
            $path = $request.Url.AbsolutePath
            if ($request.HttpMethod -eq 'GET' -and ($path -eq '/' -or $path -eq '/index.html')) {
                Write-Response $response 200 'text/html' ([System.IO.File]::ReadAllText($page, $utf8))
            } elseif ($request.HttpMethod -eq 'POST' -and $path -eq '/api') {
                # A custom header forces a CORS preflight, so other sites cannot drive the engine.
                if ($request.Headers['X-Calc'] -ne '1') {
                    Write-Response $response 403 'text/plain' 'forbidden'
                } elseif ($request.ContentLength64 -lt 0 -or $request.ContentLength64 -gt 4096) {
                    Write-Response $response 413 'text/plain' 'request too large'
                } else {
                    $reader = New-Object System.IO.StreamReader($request.InputStream, $utf8)
                    $command = $reader.ReadToEnd() -replace '[\r\n]', ' '
                    if ($script:engine.HasExited) { Start-Engine }
                    Write-Response $response 200 'application/json' (Send-Engine $command)
                }
            } else {
                Write-Response $response 404 'text/plain' 'not found'
            }
        } catch {
            Write-Warning $_.Exception.Message
            try { Write-Response $response 500 'text/plain' 'bridge error' } catch { }
        }
    }
} finally {
    $listener.Close()
    if ($script:engine -and -not $script:engine.HasExited) { $script:engine.Kill() }
}
