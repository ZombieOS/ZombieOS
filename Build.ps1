$ErrorActionPreference = 'Stop'
Push-Location -LiteralPath $PSScriptRoot
try {
    if ($env:OS -eq 'Windows_NT') {
        # Use Linux paths for these overrides, e.g. /opt/zsharp/bin/zsharp.
        $previous = $env:WSLENV
        try {
            $env:WSLENV = (@($previous, 'ZOS_ZSHARP', 'ZOS_ZIG') | Where-Object { $_ }) -join ':'
            wsl.exe --cd $PSScriptRoot --exec bash ./tools/build-release --root-iso
        } finally {
            $env:WSLENV = $previous
        }
    } else {
        bash ./tools/build-release --root-iso
    }
    if ($LASTEXITCODE -ne 0) { throw 'ZombieOS build failed. Aborting git commit and push.' }
    git add .
    if ($LASTEXITCODE -ne 0) { throw 'Could not stage ZombieOS.' }
    $VERSION = (Get-Content -LiteralPath 'VERSION' -Raw).Trim()
    git commit -m "ZombieOS $VERSION"
    if ($LASTEXITCODE -ne 0) { throw 'Could not commit ZombieOS.' }
    git push -u origin main
    if ($LASTEXITCODE -ne 0) { throw 'Could not push ZombieOS.' }
} finally {
    Pop-Location
}
