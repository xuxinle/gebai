@echo off
REM ==========================================================================
REM  Shuangtian multi-language bindings - single entry point.
REM
REM    run.bat                  run all six languages' tests
REM    run.bat --window         also run the real-window test on top of that
REM    run.bat --examples       run the demo examples (headless, saves PNG)
REM    run.bat --examples --window   run the real-window examples
REM    run.bat --rebuild        rebuild st_c.dll first
REM    run.bat --only go        run just one language
REM
REM  NOTE: this file is pure ASCII on purpose. A .bat containing UTF-8 Chinese
REM  gets mangled when cmd.exe reads it as GBK, and the fragments then run as
REM  commands ("'XXXX' is not recognized...").
REM ==========================================================================
setlocal enabledelayedexpansion

REM UTF-8 console once, up front: the examples print Chinese, and GBK would
REM turn that into mojibake that buries the pass/fail signal.
chcp 65001 > nul

cd /d "%~dp0"

set "MODE=tests"
set "WINDOW=0"
set "REBUILD=0"
set "ONLY="
set "OUTDIR="

REM Collect the first non-option argument as the output directory.
REM Using %~3 (positional) was wrong: it silently fell through to %CD%
REM when the flags came in a different order, so images landed in bindings/.
:parse
if "%~1"=="" goto parsed
if /I "%~1"=="--examples" set "MODE=examples"
if /I "%~1"=="--window"   set "WINDOW=1"
if /I "%~1"=="--rebuild"  set "REBUILD=1"
if /I "%~1"=="--only"     (
    set "ONLY=%~2"
    shift
) else (
    echo %~1 | findstr /b /c:"--" > nul || if not defined OUTDIR set "OUTDIR=%~1"
)
shift
goto parse
:parsed

REM --- toolchain (cargo / java are often missing from the system PATH) ---
set "PATH=D:\program\mingw\bin;%USERPROFILE%\.cargo\bin;D:\program\jdk-25.0.5.1\bin;%PATH%"
set "CSC=C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe"

REM --- st_c.dll must exist, and each binding dir needs its own copy ---
set "DLL=..\build\dev\bin\st_c.dll"
if "%REBUILD%"=="1" (
    echo [0/6] rebuilding st_c.dll ...
    pushd ..
    build\dev\bin\st.exe build st_c --profile=dev
    if errorlevel 1 (
        echo [FAIL] st_c build failed
        popd
        exit /b 1
    )
    popd
)
if not exist "%DLL%" (
    echo [FAIL] missing %DLL%
    echo        build first:  build\dev\bin\st.exe build st_c --profile=dev
    echo        or pass --rebuild
    exit /b 1
)
for %%L in (python csharp node go rust java) do (
    if exist "%%L" copy /y "%DLL%" "%%L\st_c.dll" > nul
)
REM Rust binaries live in rust\target\release, one level deeper.
if exist "rust\target\release" copy /y "%DLL%" "rust\target\release\st_c.dll" > nul

set FAILED=0

echo.
echo ==================================================================
if "%MODE%"=="tests" (
    echo   Shuangtian bindings - tests
) else (
    echo   Shuangtian bindings - examples
)
echo ==================================================================

if "%MODE%"=="tests" goto run_tests
goto run_examples

REM ==========================================================================
REM  TESTS
REM ==========================================================================
:run_tests

call :want python || goto skip_python
echo.
echo -- Python --
pushd python
python test_all.py
if errorlevel 1 ( echo [FAIL] Python & set FAILED=1 ) else ( echo [PASS] Python )
popd
:skip_python

call :want node || goto skip_node
echo.
echo -- Node.js --
pushd node
if not exist node_modules\koffi (
    echo    first run: installing koffi ...
    call npm install --silent
)
node test_all.js
if errorlevel 1 ( echo [FAIL] Node & set FAILED=1 ) else ( echo [PASS] Node )
popd
:skip_node

call :want go || goto skip_go
echo.
echo -- Go --
pushd go
go run ./cmd/testall
if errorlevel 1 ( echo [FAIL] Go & set FAILED=1 ) else ( echo [PASS] Go )
popd
:skip_go

call :want csharp || goto skip_csharp
echo.
echo -- C# --
pushd csharp
call build.bat > nul 2>&1
if not exist testall.exe (
    echo [FAIL] C# build failed ^(run build.bat to see details^)
    set FAILED=1
) else (
    .\testall.exe
    if errorlevel 1 ( echo [FAIL] C# & set FAILED=1 ) else ( echo [PASS] C# )
)
popd
:skip_csharp

call :want rust || goto skip_rust
echo.
echo -- Rust --
pushd rust
cargo build --release --bins > nul 2>&1
if not exist target\release\testall.exe (
    echo [FAIL] Rust build failed ^(cargo build --release --bins^)
    set FAILED=1
) else (
    .\target\release\testall.exe
    if errorlevel 1 ( echo [FAIL] Rust & set FAILED=1 ) else ( echo [PASS] Rust )
)
popd
:skip_rust

call :want java || goto skip_java
echo.
echo -- Java --
pushd java
if not exist out mkdir out
javac -encoding UTF-8 -d out shuangtian\*.java > nul 2>&1
if errorlevel 1 (
    echo [FAIL] Java build failed
    set FAILED=1
) else (
    java --enable-native-access=ALL-UNNAMED -cp out shuangtian.TestAll
    if errorlevel 1 ( echo [FAIL] Java & set FAILED=1 ) else ( echo [PASS] Java )
)
popd
:skip_java

if "%WINDOW%"=="1" (
    echo.
    echo -- real window test --
    pushd python
    python example.py --window --frames 60
    if errorlevel 1 ( echo [FAIL] real window & set FAILED=1 ) else ( echo [PASS] real window )
    popd
)

goto summary

REM ==========================================================================
REM  EXAMPLES
REM ==========================================================================
:run_examples
if "%OUTDIR%"=="" set "OUTDIR=%CD%"
if not exist "%OUTDIR%" mkdir "%OUTDIR%"
for %%I in ("%OUTDIR%") do set "OUTDIR=%%~fI"

set "WF="
if "%WINDOW%"=="1" set "WF=--window"
if "%WINDOW%"=="1" set "SUFFIX=-window"

call :want python || goto skip_ex_python
echo.
echo -- Python --
pushd python
python example.py %WF% "%OUTDIR%\demo-python%SUFFIX%.png"
if errorlevel 1 ( echo [FAIL] Python & set FAILED=1 ) else ( echo [PASS] Python )
popd
:skip_ex_python

call :want node || goto skip_ex_node
echo.
echo -- Node.js --
pushd node
if not exist node_modules\koffi call npm install --silent
node example.js %WF% "%OUTDIR%\demo-node%SUFFIX%.png"
if errorlevel 1 ( echo [FAIL] Node & set FAILED=1 ) else ( echo [PASS] Node )
popd
:skip_ex_node

call :want go || goto skip_ex_go
echo.
echo -- Go --
pushd go
go run ./cmd/example %WF% "%OUTDIR%\demo-go%SUFFIX%.png"
if errorlevel 1 ( echo [FAIL] Go & set FAILED=1 ) else ( echo [PASS] Go )
popd
:skip_ex_go

call :want csharp || goto skip_ex_csharp
echo.
echo -- C# --
pushd csharp
call build.bat > nul 2>&1
if not exist example.exe (
    echo [FAIL] C# build failed
    set FAILED=1
) else (
    .\example.exe %WF% "%OUTDIR%\demo-csharp%SUFFIX%.png"
    if errorlevel 1 ( echo [FAIL] C# & set FAILED=1 ) else ( echo [PASS] C# )
)
popd
:skip_ex_csharp

call :want rust || goto skip_ex_rust
echo.
echo -- Rust --
pushd rust
cargo build --release --bins > nul 2>&1
if not exist target\release\example.exe (
    echo [FAIL] Rust build failed
    set FAILED=1
) else (
    .\target\release\example.exe %WF% "%OUTDIR%\demo-rust%SUFFIX%.png"
    if errorlevel 1 ( echo [FAIL] Rust & set FAILED=1 ) else ( echo [PASS] Rust )
)
popd
:skip_ex_rust

call :want java || goto skip_ex_java
echo.
echo -- Java --
pushd java
if not exist out mkdir out
javac -encoding UTF-8 -d out shuangtian\*.java > nul 2>&1
if errorlevel 1 (
    echo [FAIL] Java build failed
    set FAILED=1
) else (
    java --enable-native-access=ALL-UNNAMED -cp out shuangtian.Example %WF% "%OUTDIR%\demo-java%SUFFIX%.png"
    if errorlevel 1 ( echo [FAIL] Java & set FAILED=1 ) else ( echo [PASS] Java )
)
popd
:skip_ex_java

echo.
echo images: %OUTDIR%
dir /b "%OUTDIR%\demo-*%SUFFIX%.png" 2>nul

goto summary

REM ==========================================================================
:summary
echo.
echo ==================================================================
if %FAILED%==0 (
    echo   ALL PASSED
) else (
    echo   SOME FAILED - see [FAIL] above
)
echo ==================================================================
exit /b %FAILED%

REM --- helper: should we run this language? (exit code 0 = yes) ---
:want
if "%ONLY%"=="" exit /b 0
if /I "%ONLY%"=="%~1" exit /b 0
exit /b 1
