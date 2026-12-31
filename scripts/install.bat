@echo off
rem Install Nanoscript into %USERPROFILE%\.ns by running install.ps1.
rem
rem   curl -fsSLO https://github.com/liamlangli/ns/releases/latest/download/install.bat && install.bat
rem
rem Windows 10 and later ship both curl and PowerShell.
setlocal
if not defined NS_RELEASE_URL set "NS_RELEASE_URL=https://github.com/liamlangli/ns/releases"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference = 'Stop'; $b = $env:NS_RELEASE_URL.TrimEnd('/'); $u = if ($b -match '/releases$') { $b + '/latest/download/install.ps1' } else { $b + '/install.ps1' }; irm $u | iex"
if errorlevel 1 exit /b 1
endlocal
