@echo off
rem Builds farpoint_cam.dll (the Windows virtual camera's media source) with the Enterprise WDK (a mounted
rem EWDK ISO; nothing to install).
rem   build.cmd EWDK_ROOT OUT_DIR [CERT_SUBJECT]
rem OUT_DIR gets farpoint_cam.dll (signed with the code-signing certificate CERT_SUBJECT from the machine's My
rem store, if given). Needs Windows 11 (MFCreateVirtualCamera, build 22000) to run.
setlocal
set EWDK=%~1
set OUT=%~2
set CERT=%~3
if "%OUT%"=="" (echo usage: build.cmd EWDK_ROOT OUT_DIR [CERT_SUBJECT] & exit /b 2)
call "%EWDK%\BuildEnv\SetupBuildEnv.cmd" amd64 >nul 2>&1
@echo off
if not defined WindowsSdkDir (echo EWDK environment not found under %EWDK% & exit /b 1)
set K=%WindowsSdkDir%
set V=%Version_Number%
set SRC=%~dp0
if not exist "%OUT%" mkdir "%OUT%"
set OBJ=%OUT%\obj-cam
if not exist "%OBJ%" mkdir "%OBJ%"

cl /nologo /c /std:c++17 /O2 /W4 /EHsc /MT /GS /guard:cf /Zi ^
  /DUNICODE /D_UNICODE /D_WINDLL /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /DNTDDI_VERSION=0x0A00000C ^
  /I"%K%Include\%V%\um" /I"%K%Include\%V%\shared" /I"%K%Include\%V%\ucrt" /I"%K%Include\%V%\winrt" ^
  /Fo"%OBJ%\farpoint_cam.obj" /Fd"%OBJ%\farpoint_cam.pdb" "%SRC%farpoint_cam.cpp" || exit /b 1

link /nologo /DLL /OUT:"%OUT%\farpoint_cam.dll" /PDB:"%OUT%\farpoint_cam.pdb" /DEBUG /OPT:REF /OPT:ICF ^
  /DEF:"%SRC%farpoint_cam.def" /SUBSYSTEM:WINDOWS /DYNAMICBASE /NXCOMPAT /GUARD:CF /MANIFEST:NO ^
  /LIBPATH:"%K%Lib\%V%\um\x64" /LIBPATH:"%K%Lib\%V%\ucrt\x64" ^
  "%OBJ%\farpoint_cam.obj" kernel32.lib user32.lib advapi32.lib ole32.lib mfplat.lib mfuuid.lib mf.lib ^
  mfsensorgroup.lib strmiids.lib ksuser.lib || exit /b 1

if "%CERT%"=="" goto done
"%WindowsSdkVerBinPath%\signtool.exe" sign /q /sm /s My /n "%CERT%" /fd sha256 "%OUT%\farpoint_cam.dll" || exit /b 1
:done
echo built %OUT%\farpoint_cam.dll
