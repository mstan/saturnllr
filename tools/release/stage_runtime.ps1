param(
    [Parameter(Mandatory = $true)][string]$StageDir,
    [Parameter(Mandatory = $true)][string]$RuntimeDir,
    [Parameter(Mandatory = $true)][ValidateSet('x64')][string]$Architecture
)
$ErrorActionPreference = 'Stop'
$engine = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $engine 'external/release-tools/tools/release/RuntimeDllClosure.ps1')
# Explicit redistributable roots only. Never resolve from PATH or a developer's
# System32 VC installation, and verify the entire resulting import graph.
$added = @(Copy-RuntimeDllClosure -StageDir $StageDir -SearchDirs @($StageDir, $RuntimeDir))
$count = Assert-RuntimeDllClosure -StageDir $StageDir -ExpectedMachine $Architecture
@{ added = $added; binaries_verified = $count } | ConvertTo-Json -Compress
