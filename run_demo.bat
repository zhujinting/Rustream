@echo off
echo Starting GameTest Demo...

REM Set environment variables for local loopback test
set GAMETEST_RX_BIND=0.0.0.0:5000
REM set GAMETEST_UDP_TARGET=10.103.131.65:5000
REM set GAMETEST_UDP_TARGET=192.168.1.101:5000
set GAMETEST_UDP_TARGET=127.0.0.1:5000


echo Starting Receiver...
start "GameTestReceiver" GameTestReceiver\x64\Release\GameTestReceiver.exe

echo Waiting for Receiver to initialize...
timeout /t 2 /nobreak >nul

echo Starting Sender...
start "GameTestSender" GameTest\x64\Release\GameTest.exe

echo Demo started.
