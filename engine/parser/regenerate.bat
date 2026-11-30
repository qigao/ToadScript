@echo off
setlocal
set "preset=%~1"
if "%preset%"=="" set "preset=release"
pushd "%~dp0../.."
if errorlevel 1 exit /b %errorlevel%
slate build --preset "%preset%" --target toad_syntax
set "regenerate_result=%errorlevel%"
popd
exit /b %regenerate_result%
