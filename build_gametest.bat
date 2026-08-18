@echo off
echo Setting up VS 2022 Community Environment...
if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat" (
    call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvarsall.bat" (
    call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvarsall.bat" x64
) else (
    if exist "C:\Program Files (x86)\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat" (
        call "C:\Program Files (x86)\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
    ) else (
        echo Could not find vcvarsall.bat. Please check your Visual Studio installation.
        exit /b 1
    )
)

echo Building GameTest (Sender)...
msbuild GameTest\GameTest.vcxproj /p:Configuration=Release /p:Platform=x64
if %ERRORLEVEL% NEQ 0 (
    echo Sender Build Failed!
    exit /b %ERRORLEVEL%
)

echo Building GameTestReceiver (Receiver)...
msbuild GameTestReceiver\GameTestReceiver.vcxproj /p:Configuration=Release /p:Platform=x64
if %ERRORLEVEL% NEQ 0 (
    echo Receiver Build Failed!
    exit /b %ERRORLEVEL%
)

echo Build Success!
