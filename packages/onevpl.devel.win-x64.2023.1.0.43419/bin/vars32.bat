::------------------------------------------------------------------------------
:: Copyright (C) Intel Corporation
::
:: SPDX-License-Identifier: MIT
::------------------------------------------------------------------------------
:: Configure environment variables
@echo off
FOR /D %%i IN ("%~dp0\..") DO (
  set VPL_PREFIX=%%~fi
)

IF DEFINED INCLUDE (
  set "INCLUDE=%VPL_PREFIX%\include;%INCLUDE%"
) ELSE (
  set "INCLUDE=%VPL_PREFIX%\include"
)

IF DEFINED LIB (
  set "LIB=%VPL_PREFIX%\lib\x86;%LIB%"
) ELSE (
  set "LIB=%VPL_PREFIX%\lib\x86"
)

IF DEFINED PATH (
  set "PATH=%VPL_PREFIX%\bin\x86;%PATH%"
) ELSE (
  set "PATH=%VPL_PREFIX%\bin\x86"
)

IF DEFINED CMAKE_PREFIX_PATH (
  set "CMAKE_PREFIX_PATH=%VPL_PREFIX%;%CMAKE_PREFIX_PATH%"
) ELSE (
  set "CMAKE_PREFIX_PATH=%VPL_PREFIX%"
)

IF DEFINED PKG_CONFIG_PATH (
  set "PKG_CONFIG_PATH=%VPL_PREFIX%\;%PKG_CONFIG_PATH%"
) ELSE (
  set "PKG_CONFIG_PATH=%VPL_PREFIX%\"
)
set VPL_PREFIX=
