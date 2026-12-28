@echo off
cd /d "%~dp0"
cl /nologo server.c
if errorlevel 1 exit /b 1
server.exe
