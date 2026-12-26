@echo off
setlocal
set "pkg=C:\BenchTools"
set "jre=%LOCALAPPDATA%\BenchJava\zulu25.38.201-ca-jre25.0.5.1-win_aarch64\bin\java.exe"
set "report=%TEMP%\Extra-%RANDOM%-%RANDOM%.txt"
if /i "%~1"=="java" goto java
if /i "%~1"=="seven" goto seven
echo [J] Java 25 world save and load   [Z] 7-Zip LZMA benchmark
choice /c JZ /n /m "Select a workload: "
if errorlevel 3 exit /b
if errorlevel 2 goto seven
:java
if not exist "%jre%" (
  echo One-time extraction of the ARM64 Java runtime...
  "%pkg%\7z.exe" x "%pkg%\java.zip" -o"%LOCALAPPDATA%\BenchJava" -y >nul || goto failed
)
"%jre%" -Xms32m -Xmx192m -cp "%pkg%" WorldLoad >"%report%" 2>&1 || goto failed
goto done
:seven
"%pkg%\7z.exe" b 1 -mmt4 -md20 >"%report%" 2>&1 || goto failed
:done
type "%report%"
curl.exe -fsS --max-time 8 --noproxy 10.0.2.4 -H "If-None-Match: *" -T "%report%" "http://10.0.2.4/" && echo Saved to Windows iOS Shared.
echo Copy in %report%
if "%~1"=="" pause
exit /b
:failed
if exist "%report%" type "%report%"
echo Test failed.
if "%~1"=="" pause
exit /b 1
