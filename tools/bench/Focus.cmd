@echo off
setlocal
echo [C] CPU   [R] RAM   [D] Disk   [G] Graphics   [I] Install and launch   [N] Network
choice /c CRDGIN /n /m "Run one test: "
if errorlevel 7 exit /b
if errorlevel 6 (set "test=network") else if errorlevel 5 (set "test=install") else if errorlevel 4 (set "test=graphics") else if errorlevel 3 (set "test=disk") else if errorlevel 2 (set "test=ram") else (set "test=cpu")
"%~dp0QuickBench.exe" --only %test%
