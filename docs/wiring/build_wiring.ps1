# Пересборка картинки схемы из HTML.
#
#   pwsh -File docs/wiring/build_wiring.ps1
#
# 1) wiring.html рендерится headless-Edge в docs/wiring/wiring.png (1800x1430).
# 2) Для веб-интерфейса делается палитровая копия (256 цветов, ~95 КБ вместо
#    ~235 КБ) — она встроена в прошивку как /wiring.png и отдаётся с устройства,
#    внешние файлы ему не нужны.
#
# Требуется Edge (или Chrome) и Python с Pillow. Путь к Python можно передать
# параметром -Python.

[CmdletBinding()]
param(
    [string]$Python = 'python',
    [string]$Browser = ''
)

$ErrorActionPreference = 'Stop'

$here = $PSScriptRoot
$root = Split-Path -Parent (Split-Path -Parent $here)          # Projects/ESP32-C6_CCT_LED
$html = Join-Path $here 'wiring.html'
$png = Join-Path $here 'wiring.png'
$web = Join-Path $root 'firmware\cct-controller\components\cct_web\assets\wiring.png'

if (-not (Test-Path $html)) { throw "not found: $html" }

if (-not $Browser) {
    foreach ($p in @(
            "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe",
            "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe",
            "$env:ProgramFiles\Google\Chrome\Application\chrome.exe",
            "${env:ProgramFiles(x86)}\Google\Chrome\Application\chrome.exe")) {
        if (Test-Path $p) { $Browser = $p; break }
    }
}
if (-not $Browser) { throw 'Edge/Chrome not found; pass -Browser <path to msedge.exe>' }
Write-Host "browser: $Browser"

$url = ([System.Uri]$html).AbsoluteUri
$tmp = Join-Path $env:TEMP ("cct_wiring_" + [guid]::NewGuid().ToString('N') + '.png')

& $Browser --headless=new --disable-gpu --hide-scrollbars --no-proxy-server `
    --force-device-scale-factor=1 --window-size=1800,1430 --virtual-time-budget=4000 `
    --screenshot="$tmp" $url | Out-Null
if (-not (Test-Path $tmp)) { throw 'screenshot failed: no file produced' }
Copy-Item -Force $tmp $png
Remove-Item -Force $tmp
Write-Host ("docs:  {0} ({1:N0} B)" -f $png, (Get-Item $png).Length)

New-Item -ItemType Directory -Force -Path (Split-Path -Parent $web) | Out-Null
$py = @"
import os
import sys
from PIL import Image

src, dst = sys.argv[1], sys.argv[2]
im = Image.open(src).convert('RGB')
# Плоская схема: 256 цветов достаточно, разница незаметна, вес втрое меньше.
im.quantize(colors=256, method=Image.MEDIANCUT, dither=Image.Dither.NONE).save(dst, optimize=True)
print('web:   %s (%d B)' % (dst, os.path.getsize(dst)))
"@
# Скрипт кладётся в СВОЮ папку, а не в %TEMP%: sys.path[0] — каталог скрипта, и
# случайный struct.py/random.py в общем темпе ломает импорт Pillow.
$pyDir = Join-Path $env:TEMP ("cct_quant_" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $pyDir | Out-Null
$pyFile = Join-Path $pyDir 'quantize.py'
Set-Content -Path $pyFile -Value $py -Encoding utf8
& $Python $pyFile $png $web
$rc = $LASTEXITCODE
Remove-Item -Recurse -Force $pyDir
if ($rc -ne 0) { throw 'quantization failed' }
