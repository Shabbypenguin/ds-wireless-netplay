@echo off
setlocal
cd /d "%~dp0"
set KQ9E_NET_LOG=1
set OUTFILE=netlog-%COMPUTERNAME%.txt
if exist "%OUTFILE%" del "%OUTFILE%"
echo.
echo   Netplay logging is ON for this run.
echo   Log file: %CD%\%OUTFILE%
echo.
echo   Play as normal, including online, until the slowdown happens.
echo   Then close the game normally. This window will finish on its own.
echo.
rem Capture stderr (where netplay logs go) but drop chat lines ("net: chat from ...").
FourSwordsRecomp.exe 2>&1 1>nul | findstr /V /B /C:"net: chat from " > "%OUTFILE%"
echo.
echo   Done. Attach this file to a bug report or issue:
echo     %CD%\%OUTFILE%
echo.
pause
