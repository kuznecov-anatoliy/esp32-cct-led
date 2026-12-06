# Хост-тесты «чистых» модулей (§15.1: proto/fade/pwm/input собираются без
# Wi-Fi и ESP-NOW). Нужен только компилятор C17 — MSVC или gcc/clang.
#
#   pwsh -File test/host/run_tests.ps1
#
# Прошивка целиком здесь не собирается: для неё нужен ESP-IDF v5.3+ и
# idf.py build (см. ../../README.md).

[CmdletBinding()]
param(
    [string]$Compiler = 'cl',
    [switch]$KeepBuild
)

$ErrorActionPreference = 'Stop'

$host_ = $PSScriptRoot
$root = Split-Path -Parent (Split-Path -Parent $host_)
$comps = Join-Path $root 'components'
$build = Join-Path $host_ 'build'

function Find-VsDevCmd {
    foreach ($base in @('C:\Program Files\Microsoft Visual Studio', 'C:\Program Files (x86)\Microsoft Visual Studio')) {
        if (Test-Path $base) {
            $found = Get-ChildItem -Path $base -Filter 'VsDevCmd.bat' -Recurse -Depth 4 -File -ErrorAction SilentlyContinue |
                Select-Object -First 1
            if ($found) { return $found.FullName }
        }
    }
    return $null
}

if (Test-Path $build) { Remove-Item $build -Recurse -Force }
New-Item -ItemType Directory -Force -Path $build | Out-Null

$includes = @(
    'cct_common', 'cct_proto', 'cct_fade', 'cct_logic', 'cct_pwm', 'cct_input', 'cct_config',
    'cct_provision', 'cct_ip', 'cct_status'
) | ForEach-Object { Join-Path $comps (Join-Path $_ 'include') }

$sources = @(
    (Join-Path $comps 'cct_common\cct_json.c'),
    (Join-Path $comps 'cct_proto\cct_proto.c'),
    (Join-Path $comps 'cct_fade\cct_fade.c'),
    (Join-Path $comps 'cct_logic\cct_logic.c'),
    (Join-Path $comps 'cct_logic\cct_scenes.c'),
    (Join-Path $comps 'cct_pwm\cct_gamma.c'),
    (Join-Path $comps 'cct_input\cct_filter.c'),
    (Join-Path $comps 'cct_input\cct_hold.c'),
    (Join-Path $comps 'cct_input\cct_sim.c'),
    (Join-Path $comps 'cct_config\cct_params.c'),
    (Join-Path $comps 'cct_provision\prov_form.c'),
    (Join-Path $comps 'cct_ip\cct_ip.c'),
    (Join-Path $comps 'cct_status\cct_led_pattern.c'),
    (Join-Path $host_ 'test_main.c'),
    (Join-Path $host_ 'test_proto.c'),
    (Join-Path $host_ 'test_fade_logic.c'),
    (Join-Path $host_ 'test_pwm_gamma.c'),
    (Join-Path $host_ 'test_input.c'),
    (Join-Path $host_ 'test_sim.c'),
    (Join-Path $host_ 'test_params.c'),
    (Join-Path $host_ 'test_prov_form.c'),
    (Join-Path $host_ 'test_ip.c'),
    (Join-Path $host_ 'test_json.c'),
    (Join-Path $host_ 'test_led.c')
)
foreach ($s in $sources) {
    if (-not (Test-Path $s)) { throw "source not found: $s" }
}

$exe = Join-Path $build 'cct_tests.exe'

if ($Compiler -eq 'cl') {
    $vsdev = Find-VsDevCmd
    if (-not $vsdev) { throw 'VsDevCmd.bat not found: install Visual Studio with the C++ workload' }
    Write-Host "MSVC: $vsdev"
    # Импорт окружения MSVC в текущую сессию PowerShell, чтобы не собирать
    # командную строку с вложенными кавычками.
    $dump = & cmd /c "`"$vsdev`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && set"
    foreach ($line in $dump) {
        if ($line -match '^([^=]+)=(.*)$') {
            Set-Item -Path ("env:" + $matches[1]) -Value $matches[2]
        }
    }
    $clArgs = @('/nologo', '/std:c17', '/utf-8', '/W4', '/WX', '/O2', "/Fo$build\")
    foreach ($i in $includes) { $clArgs += "/I$i" }
    $clArgs += $sources
    $clArgs += "/Fe:$exe"
    & cl @clArgs
    if ($LASTEXITCODE -ne 0) { throw "compilation failed (exit $LASTEXITCODE)" }
} else {
    $gccArgs = @('-std=c17', '-Wall', '-Wextra', '-Werror', '-O2', '-o', $exe)
    foreach ($i in $includes) { $gccArgs += "-I$i" }
    $gccArgs += $sources
    $gccArgs += '-lm'
    & $Compiler @gccArgs
    if ($LASTEXITCODE -ne 0) { throw "compilation failed (exit $LASTEXITCODE)" }
}

Write-Host ''
& $exe
$rc = $LASTEXITCODE
Write-Host ''
if ($rc -eq 0) {
    Write-Host 'HOST TESTS: PASS' -ForegroundColor Green
} else {
    Write-Host "HOST TESTS: FAIL (exit $rc)" -ForegroundColor Red
}
if (-not $KeepBuild) { Remove-Item $build -Recurse -Force -ErrorAction SilentlyContinue }
exit $rc
