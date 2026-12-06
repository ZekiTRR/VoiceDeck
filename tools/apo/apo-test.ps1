# VoiceDeck sAPO: recovery and verification helper.
#
# Run from an elevated PowerShell in the repository root:
#   Set-ExecutionPolicy -Scope Process Bypass -Force
#   .\tools\apo\apo-test.ps1 -Action status
#   .\tools\apo\apo-test.ps1 -Action uninstall     # restore mic + DRM
#   .\tools\apo\apo-test.ps1 -Action install       # register the fixed APO
#   .\tools\apo\apo-test.ps1 -Action verify        # capture + inject + report
param(
    [ValidateSet('status', 'uninstall', 'install', 'verify')]
    [string]$Action = 'status',
    [string]$Device = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$exe = Join-Path $root 'build\Release\voicedeck.exe'
$apo = Join-Path $root 'build-apo\Release\VoicedeckAPO.dll'
$probe = Join-Path $root 'build\Release\wasapi_probe.exe'
$tone = Join-Path $root 'build\Release\apo_tone.exe'
$log = 'C:\ProgramData\VoiceDeck\apo.log'

if (-not $Device) {
    $settings = Join-Path $root 'build\Release\data\settings.json'
    if (Test-Path $settings) { $Device = (Get-Content $settings -Raw | ConvertFrom-Json).captureDevice }
}

function Assert-Admin {
    $isAdmin = ([Security.Principal.WindowsPrincipal] `
        [Security.Principal.WindowsIdentity]::GetCurrent()
    ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    if (-not $isAdmin) { throw 'Run this script from an elevated PowerShell.' }
}

switch ($Action) {
    'status' {
        & $exe --apo status $Device
    }
    'uninstall' {
        Assert-Admin
        & $exe --apo uninstall
        Write-Host "`nChecking that capture works again..." -ForegroundColor Cyan
        & $probe 3 $Device
    }
    'install' {
        Assert-Admin
        if (-not (Test-Path $apo)) { throw "Fixed APO build missing: $apo" }
        & $exe --apo install $Device --dll $apo
        Copy-Item $apo (Join-Path $root 'build\Release\VoicedeckAPO.dll') -Force
        & $exe --apo status $Device
    }
    'verify' {
        if (Test-Path $log) { Remove-Item $log -Force }
        Write-Host 'Opening the microphone for 12 s...' -ForegroundColor Cyan
        $probe = Start-Process -FilePath $probe -ArgumentList @('12', $Device) -PassThru -NoNewWindow `
            -RedirectStandardOutput (Join-Path $env:TEMP 'vd-probe.txt')
        Start-Sleep -Seconds 3
        & $exe --apo stats
        $tone = Start-Process -FilePath $tone -ArgumentList @('5', '440') -PassThru -NoNewWindow `
            -RedirectStandardOutput (Join-Path $env:TEMP 'vd-tone.txt')
        $probe.WaitForExit(20000) | Out-Null
        if (-not $probe.HasExited) { $probe.Kill() }
        if (-not $tone.HasExited) { $tone.Kill() }
        Write-Host "`nCapture levels (a jump to ~-20 dBFS means injection works):" -ForegroundColor Cyan
        Get-Content (Join-Path $env:TEMP 'vd-probe.txt') -ErrorAction SilentlyContinue
        Write-Host "`nsAPO log:" -ForegroundColor Cyan
        Get-Content $log -ErrorAction SilentlyContinue | Select-Object -Last 20
    }
}
