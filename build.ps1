param(
    [string] $Zig = 'zig',
    [switch] $Test
)

$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    New-Item -ItemType Directory -Force -Path 'build' | Out-Null
    $flags = @(
        '-std=c++20', '-target', 'x86_64-windows-gnu', '-Os', '-s',
        '-DUNICODE', '-D_UNICODE',
        '-Wall', '-Wextra', '-isystem', 'third_party', '-Isrc'
    )
    $storeLibraries = @('-lcrypt32', '-ladvapi32', '-lole32')
    $sources = @('src/main.cpp', 'src/platform.cpp', 'src/store.cpp', 'src/quota.cpp', 'src/update.cpp', 'build/app.res')
    & $Zig rc /fo build/app.res src/app.rc
    if ($LASTEXITCODE -ne 0) { throw 'Resource compilation failed.' }

    & $Zig c++ @flags -municode '-Wl,--subsystem,windows' -o build/CzCodexSwitch.exe @sources @storeLibraries -luuid -lcomdlg32 -lcomctl32 -lshell32 -lgdi32 -lwinhttp -lbcrypt
    if ($LASTEXITCODE -ne 0) { throw 'Application compilation failed.' }

    if ($Test) {
        & $Zig c++ @flags -municode -o build/store-tests.exe tests/store-tests.cpp src/store.cpp src/platform.cpp src/quota.cpp src/update.cpp @storeLibraries -luuid -lshell32 -lcomdlg32 -lwinhttp -lbcrypt
        if ($LASTEXITCODE -ne 0) { throw 'Test compilation failed.' }
        & .\build\store-tests.exe
        if ($LASTEXITCODE -ne 0) { throw 'Store tests failed.' }
    }
} finally {
    Pop-Location
}
