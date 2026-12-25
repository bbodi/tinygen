@echo off
rem Builds the test generators with MSVC (warnings are errors), emits the Windows objects, the
rem objects of the other targets and the C output, and links and runs smoke, abi, cgen, coverage,
rem frame and opt against them at /Od and /O2. Run it from the repository root; it calls
rem vcvars64.bat itself when cl is not on the path. The outputs go to build\msvc.
rem
rem   test\run.bat            with MSVC's cl and link
rem   test\run.bat clang-cl   with LLVM's clang-cl, outputs in build\clang-cl
rem
rem limits and unsupported run on their own; frame, coverage and opt have their objects and mains
rem like the others (frame and opt have no C output). grow.c is not here: it forks, so it is POSIX only.
rem
rem cl's C has no weak or common symbols, so smoke-c.c is built with TG_SMOKE_C: smoke.c leaves
rem them out of its C output under cl, and smoke_main.c leaves out the check that needs them.
setlocal
set CC=cl
set "O=build\msvc"
if not "%~1"=="" (
	set "CC=%~1"
	set "O=build\%~n1"
)
rem the other targets whose objects are emitted and only checked by the generator
set "XT=linux-x64 linux-arm64 macos-x64 macos-arm64"
where cl >nul 2>nul || call :vcvars || exit /b 2
call :file_cc "%CC%.exe" && goto have_cc
call :file_cc "%CC%" && goto have_cc
where "%CC%" >nul 2>nul && goto have_cc
echo "%CC%" is not on the path
exit /b 2
:have_cc
if not exist "%O%" mkdir "%O%"
set failed=0

echo building the generators
for %%t in (smoke abi cgen frame coverage opt) do (
	"%CC%" /nologo /std:c11 /W3 /WX /DTG_CHECK_IR /Iinclude test\%%t.c src\tinygen.c "/Fo%O%\\" "/Fe:%O%\%%t.exe" || exit /b 1
)
"%CC%" /nologo /std:c11 /O2 /W3 /WX /DTG_CHECK_IR /Iinclude test\bench.c src\tinygen.c "/Fo%O%\\" "/Fe:%O%\bench.exe" || exit /b 1

echo running the limits and unsupported tests
rem limits writes and removes two generated files in %O%; it fails if one is already there
"%CC%" /nologo /std:c11 /W3 /WX /Zi /Iinclude test\limits.c src\tinygen.c "/Fo%O%\\" "/Fd%O%\\" "/Fe:%O%\limits.exe" && "%O%\limits.exe" "%O%\limits-write-obj.tmp" "%O%\limits-write-c.tmp" || call :fail limits
"%CC%" /nologo /std:c11 /W3 /WX /Zi /Iinclude test\unsupported.c src\tinygen.c "/Fo%O%\\" "/Fd%O%\\" "/Fe:%O%\unsupported.exe" && "%O%\unsupported.exe" || call :fail unsupported

echo emitting the objects and the C
for %%t in (smoke abi cgen coverage) do (
	"%O%\%%t.exe" "%O%\%%t.obj" windows || call :fail emit %%t
	"%O%\%%t.exe" "%O%\%%t-c.c" c || call :fail emit %%t-c
)
"%O%\smoke.exe" "%O%\smoke-dwarf.obj" windows-dwarf || call :fail emit smoke-dwarf
"%O%\frame.exe" "%O%\frame.obj" windows || call :fail emit frame
"%O%\opt.exe" "%O%\opt.obj" windows || call :fail emit opt
"%O%\bench.exe" "%O%\bench.obj" windows 2000 2000 >nul || call :fail emit bench
rem the objects once more with TYG_OPT_FAST
for %%t in (smoke abi cgen coverage) do (
	"%O%\%%t.exe" "%O%\%%t-fast.obj" windows fast || call :fail emit %%t-fast
)
"%O%\frame.exe" "%O%\frame-fast.obj" windows fast || call :fail emit frame-fast
"%O%\opt.exe" "%O%\opt-fast.obj" windows fast || call :fail emit opt-fast
"%O%\bench.exe" "%O%\bench-fast.obj" windows 2000 2000 fast >nul || call :fail emit bench-fast
rem and with TYG_OPT_O2 and TYG_OPT_O3; abi without PIC too, where O3 inlines global procedures
for %%l in (o2 o3) do (
	for %%t in (smoke abi cgen coverage frame opt) do "%O%\%%t.exe" "%O%\%%t-%%l.obj" windows %%l || call :fail emit %%t-%%l
	"%O%\smoke.exe" "%O%\smoke-dwarf-%%l.obj" windows-dwarf %%l || call :fail emit smoke-dwarf-%%l
	"%O%\abi.exe" "%O%\abi-nopic-%%l.obj" windows nopic %%l || call :fail emit abi-nopic-%%l
	"%O%\bench.exe" "%O%\bench-%%l.obj" windows 2000 2000 %%l >nul || call :fail emit bench-%%l
)
rem the objects of the other targets: only the generators run on them
for %%t in (smoke abi coverage frame opt) do (
	for %%x in (%XT%) do "%O%\%%t.exe" "%O%\%%t-%%x.o" %%x || call :fail emit %%t-%%x
)
for %%x in (%XT%) do "%O%\bench.exe" "%O%\bench-%%x.o" %%x 2000 2000 >nul || call :fail emit bench-%%x
for %%l in (o2 o3) do (
	for %%x in (%XT%) do (
		for %%t in (smoke abi coverage opt) do "%O%\%%t.exe" "%O%\%%t-%%x-%%l.o" %%x %%l || call :fail emit %%t-%%x-%%l
		"%O%\bench.exe" "%O%\bench-%%x-%%l.o" %%x 2000 2000 %%l >nul || call :fail emit bench-%%x-%%l
	)
)
rem an undefined symbol nothing refers to stays out of the object, like a C compiler's unused extern
for %%o in (smoke smoke-fast smoke-o2 smoke-o3 smoke-dwarf smoke-dwarf-o2 smoke-dwarf-o3) do (
	if not exist "%O%\%%o.obj" (call :fail %%o.obj missing) else (findstr /m tg_unused_extern "%O%\%%o.obj" >nul && call :fail %%o.obj lists an unused extern)
)
"%O%\bench.exe" "%O%\bench-c.c" c 2000 2000 >nul || call :fail emit bench-c

echo running the tests against the objects
for %%t in (smoke abi cgen coverage frame opt) do (
	call :run %%t %%t
	for %%l in (fast o2 o3) do call :run %%t %%t-%%l
)

echo running the tests against the C output
for %%o in (Od O2) do (
	"%CC%" /nologo /std:c11 /W3 /WX /%%o /DTG_SMOKE_C "%O%\smoke-c.c" test\smoke_main.c "/Fo%O%\\" "/Fe:%O%\smoke_c_%%o.exe" && "%O%\smoke_c_%%o.exe" || call :fail smoke c /%%o
	"%CC%" /nologo /std:c11 /W3 /WX /%%o /DTG_FAR_COUNT=2500 "%O%\abi-c.c" test\abi_main.c "/Fo%O%\\" "/Fe:%O%\abi_c_%%o.exe" && "%O%\abi_c_%%o.exe" || call :fail abi c /%%o
	"%CC%" /nologo /std:c11 /W3 /WX /%%o "%O%\cgen-c.c" test\cgen_main.c "/Fo%O%\\" "/Fe:%O%\cgen_c_%%o.exe" && "%O%\cgen_c_%%o.exe" || call :fail cgen c /%%o
	"%CC%" /nologo /std:c11 /W3 /WX /%%o "%O%\coverage-c.c" test\coverage_main.c "/Fo%O%\\" "/Fe:%O%\coverage_c_%%o.exe" && "%O%\coverage_c_%%o.exe" || call :fail coverage c /%%o
	"%CC%" /nologo /std:c11 /W3 /WX /%%o /c "%O%\bench-c.c" "/Fo%O%\bench-c.obj" || call :fail bench c /%%o
)

if %failed% neq 0 (
	echo some tests FAILED
	exit /b 1
)
echo all passed
exit /b 0

:fail
echo FAILED: %*
set failed=1
exit /b 0

:file_cc
if not exist "%~1" exit /b 1
set "a=%~a1"
if not defined a exit /b 1
if /i "%a:~0,1%"=="d" (set "a=" & exit /b 1)
set "a="
set "CC=%~f1"
exit /b 0

:run
rem links test\<%1>_main.c with %O%\<%2>.obj and runs it, at /Od with debug info and at /O2
set "std=/std:c11"
if "%1"=="smoke" set "std="
"%CC%" /nologo %std% /Zi /Od test\%1_main.c "%O%\%2.obj" "/Fo%O%\\" "/Fd%O%\\" "/Fe:%O%\%2_Od.exe" /link /DEBUG:FULL && "%O%\%2_Od.exe" || call :fail %2 /Od
"%CC%" /nologo %std% /O2 test\%1_main.c "%O%\%2.obj" "/Fo%O%\\" "/Fe:%O%\%2_O2.exe" && "%O%\%2_O2.exe" || call :fail %2 /O2
exit /b 0

:vcvars
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%vswhere%" (
	echo cl is not on the path and vswhere.exe is missing: run from an x64 Native Tools prompt
	exit /b 1
)
for /f "usebackq delims=" %%p in (`"%vswhere%" -latest -products * -property installationPath`) do set "vs=%%p"
if not defined vs (
	echo cl is not on the path and vswhere found no Visual Studio
	exit /b 1
)
rem vcvars64.bat runs vswhere.exe itself, from the path
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%vs%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
exit /b 0
