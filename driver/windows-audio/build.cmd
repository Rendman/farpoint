@echo off
rem Builds and test-signs farpoint-audio (Farpoint Speakers / Farpoint Microphone, a WaveRT virtual audio
rem driver based on Microsoft's SimpleAudioSample) with the Enterprise WDK's msbuild.
rem   build.cmd EWDK_ROOT OUT_DIR VERSION [CERT_SUBJECT]
rem OUT_DIR gets the driver package (.sys, .inf, .cat), signed with CERT_SUBJECT from the machine's My store.
setlocal
set EWDK=%~1
set OUT=%~2
set VER=%~3
set CERT=%~4
if "%VER%"=="" (echo usage: build.cmd EWDK_ROOT OUT_DIR VERSION [CERT_SUBJECT] & exit /b 2)
call "%EWDK%\BuildEnv\SetupBuildEnv.cmd" amd64 >nul 2>&1
@echo off
if not defined WindowsSdkDir (echo EWDK environment not found under %EWDK% & exit /b 1)
set SRC=%~dp0
if not exist "%OUT%" mkdir "%OUT%"
msbuild "%SRC%SimpleAudioSample.sln" /nologo /m /v:minimal /p:Configuration=Release /p:Platform=x64 ^
  /p:SignMode=Off /p:InfVerif_AdditionalOptions="/msft" > "%OUT%\msbuild.log" 2>&1
if errorlevel 1 (findstr /i /c:"error" "%OUT%\msbuild.log" & exit /b 1)
set PKG=%SRC%x64\Release\package
copy /y "%PKG%\*.sys" "%OUT%\" >nul
copy /y "%PKG%\*.inf" "%OUT%\" >nul
del /q "%OUT%\*.cat" 2>nul
"%WindowsSdkVerBinPath%\stampinf.exe" -f "%OUT%\SimpleAudioSample.inf" -a amd64 -d * -v %VER% >nul 2>&1
if "%CERT%"=="" goto cat
"%WindowsSdkVerBinPath%\signtool.exe" sign /q /sm /s My /n "%CERT%" /fd sha256 "%OUT%\SimpleAudioSample.sys" || exit /b 1
:cat
"%WindowsSdkVerBinPath%\..\x86\inf2cat.exe" /driver:"%OUT%" /os:10_VB_X64 /uselocaltime >"%OUT%\inf2cat.log" 2>&1
if errorlevel 1 (type "%OUT%\inf2cat.log" & exit /b 1)
if "%CERT%"=="" goto done
"%WindowsSdkVerBinPath%\signtool.exe" sign /q /sm /s My /n "%CERT%" /fd sha256 "%OUT%\simpleaudiosample.cat" || exit /b 1
:done
dir /b "%OUT%"
echo built %OUT%
