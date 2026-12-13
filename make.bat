@echo off
rem The Makefile for Windows, with MSVC or clang-cl. tinygen is one translation unit:
rem src\tinygen.c includes every other src\*.c. Run it from the repository root; it calls
rem vcvars64.bat itself when cl is not on the path.
rem
rem   make.bat              build\tinygen.obj and build\tinygen.lib
rem   make.bat test         test\run.bat
rem   make.bat bench        build and run the benchmark on the windows target
rem   make.bat examples     build and run examples\hello.c and examples\add.c
rem   make.bat clean        remove build\, like make clean
rem
rem /std:c11 is the lowest mode that gives MSVC the C99 the source uses: cl has no /std:c99,
rem and without /std it compiles a C89 dialect. It needs Visual Studio 2019 16.8 or later.
rem
rem A second argument picks the compiler: make.bat test clang-cl. CFLAGS and BENCH_ARGS
rem from the environment replace the defaults below.
setlocal
cd /d "%~dp0"
set "TARGET=%~1"
if "%TARGET%"=="" set TARGET=all
set CC=cl
if not "%~2"=="" set "CC=%~2"
if not defined CFLAGS set CFLAGS=/O2 /W3
if not defined BENCH_ARGS set BENCH_ARGS=40000 50000
set B=build

if /i "%TARGET%"=="all"   goto lib
if /i "%TARGET%"=="lib"   goto lib
if /i "%TARGET%"=="test"  goto test
if /i "%TARGET%"=="bench" goto bench
if /i "%TARGET%"=="examples" goto examples
if /i "%TARGET%"=="clean" goto clean
echo usage: make.bat [all^|lib^|test^|bench^|examples^|clean] [cl^|clang-cl]
exit /b 2

:lib
call :tools || exit /b 2
if not exist "%B%" mkdir "%B%"
"%CC%" /nologo /std:c11 %CFLAGS% /Iinclude /c src\tinygen.c "/Fo%B%\tinygen.obj" || exit /b 1
lib /nologo "/out:%B%\tinygen.lib" "%B%\tinygen.obj" || exit /b 1
exit /b 0

:test
if "%~2"=="" (call test\run.bat) else (call test\run.bat "%~2")
exit /b %errorlevel%

:bench
call :tools || exit /b 2
if not exist "%B%\obj" mkdir "%B%\obj"
"%CC%" /nologo /std:c11 %CFLAGS% /Iinclude test\bench.c src\tinygen.c "/Fo%B%\obj\\" "/Fe:%B%\bench.exe" || exit /b 1
"%B%\bench.exe" "%B%\bench.obj" windows %BENCH_ARGS%
exit /b %errorlevel%

:examples
call :lib || exit /b 1
if not exist "%B%\examples" mkdir "%B%\examples"
"%CC%" /nologo /std:c11 %CFLAGS% /Iinclude examples\hello.c "%B%\tinygen.lib" "/Fo%B%\examples\\" "/Fe:%B%\examples\hello_gen.exe" || exit /b 1
pushd "%B%\examples"
hello_gen.exe && move /y hello.o hello.obj >nul && "%CC%" /nologo hello.obj /Fe:hello.exe /link /defaultlib:libcmt && hello.exe
set rc=%errorlevel%
popd
if not "%rc%"=="0" exit /b 1
"%CC%" /nologo /std:c11 %CFLAGS% /Iinclude examples\add.c "%B%\tinygen.lib" "/Fo%B%\examples\\" "/Fe:%B%\examples\add_gen.exe" || exit /b 1
"%B%\examples\add_gen.exe" "%B%\examples\add.obj" || exit /b 1
"%CC%" /nologo examples\add_main.c "%B%\examples\add.obj" "/Fo%B%\examples\\" "/Fe:%B%\examples\add.exe" || exit /b 1
"%B%\examples\add.exe"
exit /b %errorlevel%

:clean
if exist "%B%" rmdir /s /q "%B%"
exit /b 0

rem puts the compiler on the path, through vcvars64.bat if cl is missing
:tools
where cl >nul 2>nul || call :vcvars || exit /b 1
call :file_cc "%CC%.exe" && exit /b 0
call :file_cc "%CC%" && exit /b 0
where "%CC%" >nul 2>nul && exit /b 0
echo "%CC%" is not on the path
exit /b 1

:file_cc
if not exist "%~1" exit /b 1
set "a=%~a1"
if not defined a exit /b 1
if /i "%a:~0,1%"=="d" (set "a=" & exit /b 1)
set "a="
set "CC=%~f1"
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
