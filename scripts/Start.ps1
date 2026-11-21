[CmdletBinding()]
param()
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$executable = Join-Path $projectRoot 'build\Soundee_artefacts\Release\Soundee.exe'
if (-not (Test-Path -LiteralPath $executable)) { & (Join-Path $PSScriptRoot 'Build.ps1') }
# Soundee is a GUI app: PowerShell does not wait for it or set $LASTEXITCODE.
Start-Process -FilePath $executable
