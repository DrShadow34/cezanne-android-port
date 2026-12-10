@echo off
rem LineageOS 24 (Android 17) test build for the Redmi K30 Ultra (cezanne).
rem ERASES ALL USER DATA. Phone in fastboot mode (Volume Down + Power),
rem bootloader unlocked. See README.txt first.
cd /d "%~dp0"
fastboot getvar product 2>&1 | findstr /r /c:"^product: *cezanne" >nul
if errorlevel 1 (
    echo This is not a Redmi K30 Ultra. Stopping.
    exit /b 1
)
set /p answer=This erases everything on the phone. Type YES to go on: 
if not "%answer%"=="YES" (
    echo Nothing was changed.
    exit /b 1
)
fastboot flash boot boot.img || exit /b 1
fastboot flash super super.img || exit /b 1
fastboot erase userdata
fastboot erase metadata
fastboot erase cache
fastboot flash userdata zero-userdata.img || exit /b 1
fastboot flash metadata zero-metadata.img || exit /b 1
fastboot flash cache zero-cache.img || exit /b 1
fastboot reboot
echo Done. The first boot takes a few minutes.
