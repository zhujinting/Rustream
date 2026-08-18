@echo off
REM Set up Visual Studio environment (Professional edition)
call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvarsall.bat" x64

REM Build simple_decode
cl /I"packages\onevpl.devel.win-x64.2023.1.0.43419\lib\native\include\vpl" /I"packages\onevpl.devel.win-x64.2023.1.0.43419\lib\native\include" GameTestReceiver\simple_decode.cpp /link "packages\onevpl.devel.win-x64.2023.1.0.43419\lib\native\win-x64\vpl.lib" d3d11.lib dxgi.lib

echo Build complete.