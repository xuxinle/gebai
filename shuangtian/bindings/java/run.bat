@echo off
cd /d "D:\code\gebai-pro\shuangtian\bindings\java"
set PATH=D:\program\jdk-25.0.5.1\bin;D:\program\mingw\bin;%PATH%
java --enable-native-access=ALL-UNNAMED -cp out shuangtian.SelfTest
echo run_exit=%ERRORLEVEL%
