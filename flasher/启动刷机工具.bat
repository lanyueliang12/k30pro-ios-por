@echo off
chcp 65001 >nul
cd /d "%~dp0"

if exist "%~dp0K30Pro-iOS-Flasher.exe" (
    start "" "%~dp0K30Pro-iOS-Flasher.exe"
    exit /b 0
)

where pythonw >nul 2>nul
if %errorlevel%==0 (
    start "" pythonw "%~dp0app.py"
    exit /b 0
)

if exist "C:\Program Files (x86)\Microsoft Visual Studio\Shared\Python39_64\pythonw.exe" (
    start "" "C:\Program Files (x86)\Microsoft Visual Studio\Shared\Python39_64\pythonw.exe" "%~dp0app.py"
    exit /b 0
)

python "%~dp0app.py"
if %errorlevel% neq 0 pause
