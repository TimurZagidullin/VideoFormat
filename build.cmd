@echo off
setlocal
cd /d "%~dp0"
if not exist build mkdir build
rc /nologo /c65001 /fo build\VideoFormat.res VideoFormat.rc
if errorlevel 1 exit /b %errorlevel%
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /utf-8 main.cpp build\VideoFormat.res /Fobuild\main.obj /Febuild\VideoFormat.exe user32.lib advapi32.lib shell32.lib ole32.lib uuid.lib comctl32.lib gdi32.lib gdiplus.lib dwmapi.lib /link /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup
exit /b %errorlevel%
