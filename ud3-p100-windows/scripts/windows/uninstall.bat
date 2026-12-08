@echo off
rem Removes the "P100 setup then Windows" boot entry and the files from the EFI partition.
setlocal EnableExtensions
title UD3 P100 permanent uninstall
net session >nul 2>&1
if errorlevel 1 goto notadmin

set "ESP="
for %%L in (S T U V W Y Z R Q P) do if not defined ESP if not exist %%L:\ set "ESP=%%L"
if not defined ESP goto noletter
mountvol %ESP%: /S
if errorlevel 1 goto nomount

if not exist %ESP%:\EFI\ud3\entry.txt goto noentry
for /f "usebackq delims=" %%G in ("%ESP%:\EFI\ud3\entry.txt") do bcdedit /delete %%G
goto files
:noentry
echo No recorded boot entry found. If one is still listed by "bcdedit /enum firmware", delete it by hand.
:files
if exist %ESP%:\EFI\ud3 rmdir /s /q %ESP%:\EFI\ud3
mountvol %ESP%: /D >nul 2>&1
echo Removed. Windows Boot Manager starts directly again (the P100 cards will show Code 12 without the USB stick).
goto end

:notadmin
echo This must run as administrator: right-click uninstall.bat and choose "Run as administrator".
goto end
:noletter
echo No free drive letter found for the EFI partition. Nothing was changed.
goto end
:nomount
echo Could not mount the EFI partition. Nothing was changed.
goto end
:end
echo.
pause
endlocal
