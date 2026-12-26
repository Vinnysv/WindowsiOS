@echo off
echo Optional internet speed test. Downloads 8 MiB of test data from speed.cloudflare.com.
choice /M "Continue"
if errorlevel 2 exit /b
"%~dp0QuickBench.exe" --internet
