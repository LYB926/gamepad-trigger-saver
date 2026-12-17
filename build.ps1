param(
    [string]$Output = "rt_fixer.exe"
)

$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $Root

$env:PATH = "$(Resolve-Path .\mingw64\bin);$env:PATH"

g++ --version

$Flags = @(
    "-std=c++17",
    "-O2",
    "-Wall",
    "-Wextra",
    "-mwindows",
    "-municode",
    "-static",
    "-static-libgcc",
    "-static-libstdc++",
    "-DUNICODE",
    "-D_UNICODE",
    "-finput-charset=UTF-8",
    "-Ithird_party/ViGEmClient/include",
    "-Ithird_party/ViGEmClient/src",
    "src/rt_fixer.cpp",
    "third_party/ViGEmClient/src/ViGEmClient.cpp",
    "-o", $Output,
    "-lsetupapi",
    "-lwinmm",
    "-lshell32",
    "-luser32",
    "-lole32",
    "-luuid"
)

& g++ @Flags
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

Write-Host "Build succeeded: $(Resolve-Path $Output)"
