[CmdletBinding()]
param(
    [string]$Zig = 'zig',
    [string]$OutputDirectory
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$build = Join-Path $root '.build'
$release = if ($OutputDirectory) { $OutputDirectory } else { Join-Path $root 'release' }
New-Item -ItemType Directory -Force -Path $build, $release | Out-Null
$resource = Join-Path $build 'SlurmMonitor.res'
$exe = Join-Path $release 'SlurmMonitor.exe'

Push-Location (Join-Path $root 'assets')
try {
    & $Zig rc /c 65001 /fo $resource SlurmMonitor.rc
    if ($LASTEXITCODE) { throw 'Windows resource compilation failed.' }
} finally {
    Pop-Location
}

$sources = Get-ChildItem -LiteralPath (Join-Path $root 'src') -Filter '*.cpp' -File |
    ForEach-Object FullName
$options = @('-target', 'x86_64-windows-gnu', '-march=x86_64', '-std=c++20', '-DUNICODE', '-D_UNICODE',
    '-DWINVER=0x0A00', '-DNOMINMAX', '-DWIN32_LEAN_AND_MEAN',
    '-DNDEBUG', '-Os', '-s', '-municode', '-Wall', '-Wextra')
$libraries = @('-lcomctl32', '-lcomdlg32', '-lgdi32', '-ldwmapi', '-luxtheme', '-lshell32',
    '-lole32', '-luuid', '-ladvapi32', '-luser32')
& $Zig c++ @options @sources $resource @libraries '-Wl,--subsystem,windows' -o $exe
if ($LASTEXITCODE) { throw 'Slurm Monitor compilation failed.' }
Get-Item -LiteralPath $exe | Select-Object FullName, Length
