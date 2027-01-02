@echo off
setlocal EnableExtensions DisableDelayedExpansion
rem 仅在本次构建中恢复系统模块搜索路径，避免误加载 PowerShell 7 的同名模块。
set "PSModulePath="
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0windows\build.ps1" -AppsRelease -Cache "%~dp0.build"
exit /b %errorlevel%
