@echo off
setlocal
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /utf-8 main.cpp /Fobuild\main.obj /Febuild\VideoFormat.exe user32.lib advapi32.lib shell32.lib ole32.lib uuid.lib
exit /b %errorlevel%
