@echo off
setlocal EnableExtensions DisableDelayedExpansion
pushd "%~dp0" || exit /b 1
set "locator=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "vs="
for /f "usebackq delims=" %%i in (`"%locator%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vs=%%i"
if not defined vs (
  echo Visual Studio C++ x64 tools not found.
  goto fail
)
call "%vs%\VC\Auxiliary\Build\vcvars64.bat" >nul || goto fail
call :verify libusb.h A61260AB145B051B86DF2B0575956F01810190ABE2C7DF6ACA831C33BDC8082C || goto fail
call :verify libusb-1.0.lib 758F11471AE1222A64CC2F14DA1644A14E9D6884EF14E805E9446B0F8FEDDD3E || goto fail
call :verify libusb-1.0.dll 5BD409849825009B6FE25861A6147F76D256AAB248F07049D78387E3BFF12D94 || goto fail
set "stage=%TEMP%\PongoTerm-%RANDOM%-%RANDOM%"
mkdir "%stage%" || goto fail
copy /y "libusb\libusb-1.0.dll" "%stage%\" >nul || goto fail
cl.exe /Fo"%stage%\pongoterm.obj" /Fe"%stage%\pongoterm.exe" @src\msvc.rsp || goto fail
"%stage%\pongoterm.exe" --help || goto fail
copy /y "%stage%\libusb-1.0.dll" . >nul || goto fail
copy /y "%stage%\pongoterm.exe" . >nul || goto fail
del /q "%stage%\pongoterm.obj" "%stage%\pongoterm.exe" "%stage%\libusb-1.0.dll"
rmdir "%stage%"
echo Built "%CD%\pongoterm.exe"
popd
exit /b 0

:verify
"%SystemRoot%\System32\certutil.exe" -hashfile "libusb\%~1" SHA256 | "%SystemRoot%\System32\findstr.exe" /i /x "%~2" >nul
if errorlevel 1 (
  echo Could not verify libusb\%~1.
  exit /b 1
)
exit /b 0

:fail
echo Build failed. Close any running copy before rebuilding.
popd
exit /b 1
