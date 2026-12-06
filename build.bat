@echo off
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if not exist build mkdir build
rc /nologo /fo build\app.res app.rc
cl /nologo /EHsc /std:c++17 /await /W4 /DUNICODE /D_UNICODE /O2 /Fo:build\ /Fe:build\BluetoothTrayIcon.exe bt_tray_icon.cpp build\app.res /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib ole32.lib windowsapp.lib
if errorlevel 1 (echo BUILD FAILED) else (echo BUILD OK)
