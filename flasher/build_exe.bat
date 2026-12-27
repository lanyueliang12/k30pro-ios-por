@echo off
chcp 65001 >nul
cd /d "%~dp0"

set "PY_EXE=python"
where python >nul 2>nul
if %errorlevel% neq 0 (
    set "PY_EXE=C:\Program Files (x86)\Microsoft Visual Studio\Shared\Python39_64\python.exe"
)

echo [1/2] 正在使用 PyInstaller 打包独立 EXE...
"%PY_EXE%" -m PyInstaller --noconfirm --clean --onefile --windowed ^
    --name "K30Pro-iOS-Flasher" ^
    --hidden-import uuid ^
    --hidden-import serial.tools.list_ports ^
    --add-data "core;core" ^
    --add-data "ui;ui" ^
    --add-data "bin\apple-auth-store.exe;bin" ^
    --add-data "tools\userdata-carve.py;tools" ^
    app.py

if %errorlevel% neq 0 (
    echo [错误] 打包失败！请检查是否安装 PyInstaller。
    pause
    exit /b 1
)

copy /Y "dist\K30Pro-iOS-Flasher.exe" "K30Pro-iOS-Flasher.exe" >nul
echo [2/2] 打包成功：%~dp0K30Pro-iOS-Flasher.exe
echo 注意：镜像体积较大（>2.8GB），EXE 自动读取同目录 images\ 与 platform-tools\ 或默认路径。
pause
