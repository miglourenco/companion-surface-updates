@echo off
rem Builds CompanionSurface_Control.dll against Qt 6.2.4 (the Qt eMotion LV1 v17 ships) and the installer.
rem Needs: Visual Studio (C++), Qt 6.2.4 msvc2019_64 in C:\Qt, Inno Setup 6.
setlocal
cd /d "%~dp0"
set QT=C:\Qt\6.2.4\msvc2019_64
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || exit /b 1
python res\make_tile.py || exit /b 1
cl /nologo /O2 /W4 /MD /c companion_surface.c || exit /b 1
cl /nologo /O2 /W3 /MD /EHsc /std:c++17 /Zc:__cplusplus /permissive- /DQT_NO_DEBUG /DNDEBUG /I"%QT%\include" /c companion_surface_qt.cpp || exit /b 1
link /nologo /DLL /OUT:CompanionSurface_Control.dll companion_surface.obj companion_surface_qt.obj ^
	/LIBPATH:"%QT%\lib" Qt6Core.lib Qt6Gui.lib Qt6Widgets.lib Qt6Network.lib ws2_32.lib user32.lib winhttp.lib shell32.lib || exit /b 1
"C:\Program Files (x86)\Inno Setup 6\ISCC.exe" /Q installer.iss || exit /b 1
echo built CompanionSurface_Control.dll and out\CompanionSurface-Setup.exe
