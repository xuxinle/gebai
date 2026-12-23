@echo off
REM Compile and run one st_c C-side test.
REM Usage: run_c_test.bat ^<test name without extension^>
setlocal enabledelayedexpansion
set ROOT=D:\code\gebai-pro\shuangtian
set HERE=%~dp0

if "%~1"=="" (
    echo usage: run_c_test.bat ^<name^>
    exit /b 2
)
set NAME=%~1

pushd "%HERE%"

gcc -std=c11 -O1 -I"%ROOT%/include" -c "%ROOT%/tests/%NAME%.c" -o "%NAME%.o"
if errorlevel 1 goto fail

g++ "%NAME%.o" "%ROOT%/src/c/st_c.cpp" -std=c++23 -O1 -g1 -I"%ROOT%/include" -I"%ROOT%/third_party" -I"%ROOT%/build/dev/embed/lib/include" -L"%ROOT%/build/dev/fwlib" -Wl,--start-group -l:cap-full.a -l:base.a -Wl,--end-group -lstdc++ -lwinpthread -lws2_32 -luser32 -lgdi32 -ldwmapi -lshell32 -ldbghelp -lnanosrv -lpsapi -lsecur32 -lole32 -luuid -lshlwapi -lbcrypt -o "%NAME%.exe"
if errorlevel 1 goto fail

"%NAME%.exe"
set RUN_EXIT=%ERRORLEVEL%
echo run_exit=%RUN_EXIT%
popd
exit /b %RUN_EXIT%

:fail
echo build_failed=%ERRORLEVEL%
popd
exit /b 1
