@echo off
rem Installs the P100 setup on the internal EFI partition and adds a boot entry
rem "P100 setup then Windows" at the top of the firmware boot order.
rem Safe to run again: it replaces the files and the entry from an earlier run.
setlocal EnableExtensions
title UD3 P100 permanent install
cd /d "%~dp0"

net session >nul 2>&1
if errorlevel 1 goto notadmin
if not exist "Ud3Boot.efi" goto missing
if not exist "Ud3P100Dxe.efi" goto missing
bcdedit /enum {fwbootmgr} >nul 2>&1
if errorlevel 1 goto notuefi

set "ESP="
for %%L in (S T U V W Y Z R Q P) do if not defined ESP if not exist %%L:\ set "ESP=%%L"
if not defined ESP goto noletter

mountvol %ESP%: /S
if errorlevel 1 goto nomount
if not exist %ESP%:\EFI\Microsoft\Boot\bootmgfw.efi goto wrongpart

if not exist %ESP%:\EFI\ud3 mkdir %ESP%:\EFI\ud3
copy /y /b "Ud3Boot.efi" %ESP%:\EFI\ud3\Ud3Boot.efi >nul
if errorlevel 1 goto copyfail
copy /y /b "Ud3P100Dxe.efi" %ESP%:\EFI\ud3\Ud3P100Dxe.efi >nul
if errorlevel 1 goto copyfail
fc /b "Ud3Boot.efi" %ESP%:\EFI\ud3\Ud3Boot.efi >nul
if errorlevel 1 goto copyfail
fc /b "Ud3P100Dxe.efi" %ESP%:\EFI\ud3\Ud3P100Dxe.efi >nul
if errorlevel 1 goto copyfail
echo Files copied and verified on the EFI partition.

rem Remove the boot entry left by an earlier run, if any.
if not exist %ESP%:\EFI\ud3\entry.txt goto newentry
for /f "usebackq delims=" %%G in ("%ESP%:\EFI\ud3\entry.txt") do bcdedit /delete %%G >nul 2>&1
del %ESP%:\EFI\ud3\entry.txt >nul 2>&1

:newentry
set "GUID="
for /f "tokens=2 delims={}" %%G in ('bcdedit /copy {bootmgr} /d "P100 setup then Windows"') do set "GUID={%%G}"
if not defined GUID goto bcdfail
bcdedit /set %GUID% path \EFI\ud3\Ud3Boot.efi >nul
if errorlevel 1 goto bcdundo
bcdedit /set {fwbootmgr} displayorder %GUID% /addfirst >nul
if errorlevel 1 goto bcdundo
>%ESP%:\EFI\ud3\entry.txt echo %GUID%
mountvol %ESP%: /D >nul 2>&1

echo.
echo DONE. Boot entry %GUID% "P100 setup then Windows" is now first.
echo Remove the USB stick and restart. Windows should start by itself with both cards working.
echo If it does not, see docs/INSTALL.md (Recovery).
goto end

:notadmin
echo This must run as administrator: right-click install.bat and choose "Run as administrator".
goto end
:missing
echo Ud3Boot.efi and Ud3P100Dxe.efi must be in the same folder as install.bat. Unzip the whole folder first.
goto end
:notuefi
echo Could not read the firmware boot entries. Nothing was changed.
goto end
:noletter
echo No free drive letter found for the EFI partition. Nothing was changed.
goto end
:nomount
echo Could not mount the EFI partition. Nothing was changed.
goto end
:wrongpart
echo The mounted partition has no Windows boot manager. Nothing was changed.
mountvol %ESP%: /D >nul 2>&1
goto end
:copyfail
echo Copying to the EFI partition failed or the copy did not verify. No boot entry was added.
mountvol %ESP%: /D >nul 2>&1
goto end
:bcdundo
bcdedit /delete %GUID% >nul 2>&1
:bcdfail
echo Could not create the boot entry. The boot order was not changed.
mountvol %ESP%: /D >nul 2>&1
goto end

:end
echo.
pause
endlocal
