@echo off
rem Builds and test-signs farpoint-idd with the Enterprise WDK (a mounted EWDK ISO; nothing to install).
rem   build.cmd EWDK_ROOT OUT_DIR VERSION [CERT_SUBJECT]
rem e.g. build.cmd D:\ C:\farpoint\idd 1.0.40.0 "Farpoint Test Signing"
rem OUT_DIR gets the driver package: farpoint_idd.dll, farpoint_idd.inf, farpoint_idd.cat (signed with the
rem code-signing certificate CERT_SUBJECT from the machine's My store, if given; tools\winguest makes one).
rem Targets IddCx 1.4 / UMDF 2.31: Windows 10 2004 (19041) and later.
setlocal
set EWDK=%~1
set OUT=%~2
set VER=%~3
set CERT=%~4
if "%VER%"=="" (echo usage: build.cmd EWDK_ROOT OUT_DIR VERSION [CERT_SUBJECT] & exit /b 2)
call "%EWDK%\BuildEnv\SetupBuildEnv.cmd" amd64 >nul 2>&1
@echo off
if not defined WindowsSdkDir (echo EWDK environment not found under %EWDK% & exit /b 1)
set K=%WindowsSdkDir%
set V=%Version_Number%
set SRC=%~dp0
if not exist "%OUT%" mkdir "%OUT%"
set OBJ=%OUT%\obj
if not exist "%OBJ%" mkdir "%OBJ%"

cl /nologo /c /std:c++17 /O2 /W4 /EHsc /MT /GS /guard:cf /Zi ^
  /DUNICODE /D_UNICODE /D_WINDLL /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /DNTDDI_VERSION=0x0A000008 ^
  /DUMDF_VERSION_MAJOR=2 /DUMDF_VERSION_MINOR=31 ^
  /DIDDCX_VERSION_MAJOR=1 /DIDDCX_VERSION_MINOR=4 /DIDDCX_MINIMUM_VERSION_REQUIRED=4 ^
  /I"%K%Include\%V%\um" /I"%K%Include\%V%\shared" /I"%K%Include\%V%\ucrt" /I"%K%Include\%V%\winrt" /wd4324 ^
  /I"%K%Include\wdf\umdf\2.31" /I"%K%Include\%V%\um\iddcx\1.4" ^
  /Fo"%OBJ%\farpoint_idd.obj" /Fd"%OBJ%\farpoint_idd.pdb" "%SRC%farpoint_idd.cpp" || exit /b 1

link /nologo /DLL /OUT:"%OUT%\farpoint_idd.dll" /PDB:"%OUT%\farpoint_idd.pdb" /DEBUG /OPT:REF /OPT:ICF ^
  /SUBSYSTEM:WINDOWS /DYNAMICBASE /NXCOMPAT /GUARD:CF /MANIFEST:NO ^
  /LIBPATH:"%K%Lib\%V%\um\x64" /LIBPATH:"%K%Lib\%V%\ucrt\x64" ^
  "%OBJ%\farpoint_idd.obj" "%K%Lib\%V%\um\x64\iddcx\1.4\iddcxstub.lib" "%K%Lib\wdf\umdf\x64\2.31\WdfDriverStubUm.lib" ^
  kernel32.lib user32.lib advapi32.lib ntdll.lib d3d11.lib dxgi.lib avrt.lib || exit /b 1

copy /y "%SRC%farpoint_idd.inf" "%OUT%\farpoint_idd.inf" >nul
"%WindowsSdkVerBinPath%\stampinf.exe" -f "%OUT%\farpoint_idd.inf" -a amd64 -d * -v %VER% -u 2.31.0 >nul || exit /b 1
del /q "%OUT%\farpoint_idd.cat" 2>nul
"%WindowsSdkVerBinPath%\..\x86\inf2cat.exe" /driver:"%OUT%" /os:10_VB_X64 /uselocaltime >"%OBJ%\inf2cat.log" 2>&1
if errorlevel 1 (type "%OBJ%\inf2cat.log" & exit /b 1)
if "%CERT%"=="" goto done
"%WindowsSdkVerBinPath%\signtool.exe" sign /q /sm /s My /n "%CERT%" /fd sha256 "%OUT%\farpoint_idd.dll" "%OUT%\farpoint_idd.cat" || exit /b 1
:done
echo built %OUT%\farpoint_idd.dll
