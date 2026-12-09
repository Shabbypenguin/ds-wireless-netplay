@echo off
setlocal
cd /d "%~dp0"
set FSR_NET_LOG=1
set OUTFILE=netlog-%COMPUTERNAME%.txt
if exist "%OUTFILE%" del "%OUTFILE%"
echo.
echo   Netplay logging is ON for this run.
echo   Log file: %CD%\%OUTFILE%
echo.
echo   Play as normal, including online, until the slowdown happens.
echo   Then close the game normally. This window will finish on its own.
echo.
FourSwordsRecomp.exe 2> "%OUTFILE%"
echo.
echo   Done. Attach this file to a bug report or issue:
echo     %CD%\%OUTFILE%
echo.
pause
