@echo off
rem Builds the mod, then "RE6 Access Setup.exe" with the mod, the NVDA library, the sounds and the guide inside it,
rem and puts it in dist\ with the install instructions and the guide, plus a zip of all three.
setlocal
cd /d "%~dp0"
call "%~dp0build.cmd" || exit /b 1
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
cd /d "%~dp0installer"
rc /nologo /fo ..\build\setup.res setup.rc >..\build\setup-compile.log 2>&1 || (type ..\build\setup-compile.log & exit /b 1)
cl /nologo /std:c++17 /EHsc /O2 /MT /W3 /DUNICODE /D_UNICODE setup.cpp ..\build\setup.res /Fo..\build\setup.obj "/Fe..\build\RE6 Access Setup.exe" /link /SUBSYSTEM:WINDOWS user32.lib shell32.lib ole32.lib comctl32.lib advapi32.lib >>..\build\setup-compile.log 2>&1 || (type ..\build\setup-compile.log & exit /b 1)
cd /d "%~dp0"
if not exist dist mkdir dist
copy /y "build\RE6 Access Setup.exe" dist\ >nul
copy /y "installer\Install instructions.txt" dist\ >nul
copy /y "installer\RE6 Access guide.html" dist\ >nul
powershell -NoProfile -Command "Compress-Archive -Force -Path 'dist\RE6 Access Setup.exe','dist\Install instructions.txt','dist\RE6 Access guide.html' -DestinationPath 'dist\RE6 Access 0.51.zip'" || exit /b 1
echo Built dist\RE6 Access Setup.exe and dist\RE6 Access 0.51.zip
