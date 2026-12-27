@echo off
setlocal

if not defined BOOST_ROOT (
    echo ERROR: Set BOOST_ROOT to your Boost installation.
    exit /b 1
)

if not defined VCPKG_ROOT (
    echo ERROR: Set VCPKG_ROOT to your vcpkg installation.
    exit /b 1
)

set BOOST_BUILD_PATH=%BOOST_ROOT%
set PATH=%BOOST_ROOT%;%PATH%

b2 variant=release stage_module python=3.13 ^
    openssl-include="%VCPKG_ROOT%\installed\x64-windows\include" ^
    openssl-lib="%VCPKG_ROOT%\installed\x64-windows\lib"

exit /b %ERRORLEVEL%