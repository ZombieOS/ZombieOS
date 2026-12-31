param(
    [string]$Output,
    [string]$Compiler = $(if ($env:ZOS_ZSHARP) { $env:ZOS_ZSHARP } else { 'zsharp.exe' })
)

$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
if (!$Output) { $Output = Join-Path $project 'build/NotesOS.zapp' }
$file = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
$directory = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($file))
$workspace = Join-Path $directory.FullName ('.notesos-' + [Guid]::NewGuid().ToString('N'))
$stage = Join-Path $workspace 'NotesOS'
$previousUpdate = $env:ZSHARP_SKIP_UPDATE_CHECK
$previousIntegration = $env:ZSHARP_SKIP_DESKTOP_INTEGRATION
$previousAssociations = $env:ZSHARP_SKIP_ASSOCIATION_INSTALL
try {
    [void][IO.Directory]::CreateDirectory($stage)
    foreach ($name in 'project.zsettings', 'Main.zsharp', 'Actions.zsharp', 'Document.settings', 'Editor.zss') {
        [IO.File]::Copy((Join-Path $project $name), (Join-Path $stage $name))
    }
    $env:ZSHARP_SKIP_UPDATE_CHECK = '1'
    $env:ZSHARP_SKIP_DESKTOP_INTEGRATION = '1'
    $env:ZSHARP_SKIP_ASSOCIATION_INSTALL = '1'
    $compilerVersion = & $Compiler --version
    if ($LASTEXITCODE) { throw "Reading the Z# compiler version failed ($LASTEXITCODE)." }
    if ($compilerVersion -like 'Z# 1.*') {
        $bytecode = Join-Path $stage 'Bytecode/Actions.zbc.bin'
        [void][IO.Directory]::CreateDirectory((Split-Path -Parent $bytecode))
        & $Compiler compile (Join-Path $stage 'Actions.zsharp') -o $bytecode
        if ($LASTEXITCODE) { throw "Compiling NotesOS actions failed ($LASTEXITCODE)." }
        & $Compiler check-bytecode $bytecode
        if ($LASTEXITCODE) { throw "Checking NotesOS actions failed ($LASTEXITCODE)." }
    }
    & $Compiler package app $stage NotesOS
    if ($LASTEXITCODE) { throw "Packaging NotesOS failed ($LASTEXITCODE)." }
    $package = Join-Path $stage 'Packages/NotesOS.zapp'
    if ([IO.File]::Exists($file)) {
        [IO.File]::Replace($package, $file, (Join-Path $workspace 'previous.zapp'))
    } else {
        [IO.File]::Move($package, $file)
    }
    Write-Output $file
} finally {
    $env:ZSHARP_SKIP_UPDATE_CHECK = $previousUpdate
    $env:ZSHARP_SKIP_DESKTOP_INTEGRATION = $previousIntegration
    $env:ZSHARP_SKIP_ASSOCIATION_INSTALL = $previousAssociations
    $owned = [IO.Path]::GetFullPath($workspace)
    if ([IO.Path]::GetDirectoryName($owned) -eq $directory.FullName -and
        [IO.Path]::GetFileName($owned) -match '^\.notesos-[a-f0-9]{32}$' -and
        [IO.Directory]::Exists($owned)) {
        Remove-Item -LiteralPath $owned -Recurse -Force
    }
}
