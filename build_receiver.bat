@echo off
call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvarsall.bat" x64
msbuild GameTestReceiver\GameTestReceiver.vcxproj /p:Configuration=Release /p:Platform=x64
