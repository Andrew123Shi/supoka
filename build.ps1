$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$src = Join-Path $root "supoka.c"
$out = Join-Path $root "supoka.dll"

$clang = Get-Command clang -ErrorAction SilentlyContinue
if (-not $clang) {
    $candidates = @(
        "D:\tools\llvm-mingw-20261215-ucrt-x86_64\bin\clang.exe",
        "$env:LOCALAPPDATA\Microsoft\WinGet\Links\clang.exe",
        "$env:ProgramFiles\LLVM\bin\clang.exe"
    )
    $wingetPkgs = Join-Path $env:LOCALAPPDATA "Microsoft\WinGet\Packages"
    if (Test-Path $wingetPkgs) {
        $candidates += Get-ChildItem $wingetPkgs -Recurse -Filter clang.exe -ErrorAction SilentlyContinue |
            Select-Object -ExpandProperty FullName
    }
    $clangPath = $candidates | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
    if (-not $clangPath) {
        throw "clang was not found. Install LLVM-MinGW, then rerun this script."
    }
} else {
    $clangPath = $clang.Source
}

& $clangPath -shared -O2 -Wall -Wextra -o $out $src
if ($LASTEXITCODE -ne 0) {
    throw "clang failed with exit code $LASTEXITCODE"
}
Write-Host "Built $out"
