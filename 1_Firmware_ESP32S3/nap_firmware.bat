@echo off
chcp 65001 >nul
setlocal EnableDelayedExpansion
cd /d "%~dp0"

set "PORT="
if not "%~1"=="" (
    set "PORT=%~1"
    goto :flash
)

echo ==================================================
echo   T.OS - NAP FIRMWARE ESP32-S3 (2.8" LCD)
echo ==================================================
echo.
echo Dang quet cac cong COM dang ket noi...
echo.

set "COUNT=0"
for /f "tokens=1,2 delims=~" %%A in ('powershell -NoProfile -Command "Get-CimInstance Win32_PnPEntity | Where-Object { $_.Caption -match '\(COM\d+\)' } | ForEach-Object { if ($_.Caption -match '\((COM\d+)\)') { [PSCustomObject]@{ Num=[int]($matches[1] -replace 'COM',''); Out=($matches[1] + '~' + $_.Caption) } } } | Sort-Object Num | ForEach-Object { $_.Out }"') do (
    set /a COUNT+=1
    set "PORT_!COUNT!=%%A"
    echo   [!COUNT!] %%A - %%B
)

if !COUNT! EQU 0 (
    echo   [!] Khong tim thay cong COM nao. Hay cam cap USB vao ESP32-S3.
    echo.
) else (
    echo.
)

set "CHOICE="
set /p "CHOICE=Nhap so thu tu [1..%COUNT%] hoac ten cong COM (Enter = COM27): "

if "!CHOICE!"=="" (
    set "PORT=COM27"
    goto :flash
)

:: Kiem tra xem nguoi dung co nhap so thu tu hop le trong danh sach khong
set "IS_NUM=1"
for /f "delims=0123456789" %%X in ("!CHOICE!") do set "IS_NUM=0"

if "!IS_NUM!"=="1" (
    if !CHOICE! GEQ 1 if !CHOICE! LEQ !COUNT! (
        for %%I in (!CHOICE!) do set "PORT=!PORT_%%I!"
        goto :flash
    )
    set "PORT=COM!CHOICE!"
    goto :flash
)

:: Chuan hoa chu hoa (com27 -> COM27)
for /f "usebackq delims=" %%U in (`powershell -NoProfile -Command "'!CHOICE!'.Trim().ToUpper()"`) do set "PORT=%%U"

:flash
echo.
echo ==================================================
echo   Dang nap firmware vao cong: !PORT!
echo ==================================================
echo.

set "PYTHON_EXE=C:\Users\Admin\.espressif\python_env\idf6.0_py3.14_env\Scripts\python.exe"

if exist "%PYTHON_EXE%" (
    "%PYTHON_EXE%" -m esptool --chip esp32s3 -p !PORT! -b 460800 --before=default-reset --after=hard-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 bootloader.bin 0x8000 partition-table.bin 0xd000 ota_data_initial.bin 0x800000 generated_assets.bin 0x20000 xiaozhi.bin
) else (
    echo Khong tim thay Python ESP-IDF mac dinh, thu goi esptool trong PATH...
    esptool --chip esp32s3 -p !PORT! -b 460800 --before=default-reset --after=hard-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 bootloader.bin 0x8000 partition-table.bin 0xd000 ota_data_initial.bin 0x800000 generated_assets.bin 0x20000 xiaozhi.bin
)

echo.
if %ERRORLEVEL% EQU 0 (
    echo [OK] Nap firmware thanh cong vao !PORT!!
) else (
    echo [LOI] Nap firmware that bai ^(ma loi %ERRORLEVEL%^). Hay kiem tra cong !PORT! hoac giu nut BOOT.
)
pause
