@echo off
cd /d "D:\code\gebai-pro\shuangtian\bindings\csharp"
set CSC=C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe
%CSC% /nologo /platform:x64 /target:library /out:Shuangtian.dll Native.cs Shuangtian.cs
if errorlevel 1 goto done
%CSC% /nologo /platform:x64 /out:selftest.exe Native.cs Shuangtian.cs SelfTest.cs
if errorlevel 1 goto done
REM 事件回调自测（UI -> 宿主代码）
%CSC% /nologo /platform:x64 /main:EventTest /out:eventstest.exe Native.cs Shuangtian.cs EventTest.cs
if errorlevel 1 goto done
REM 长文本往返（校验不截断 / 不返回垃圾）
%CSC% /nologo /platform:x64 /main:LongTextTest /out:longtext.exe Native.cs Shuangtian.cs LongTextTest.cs
if errorlevel 1 goto done
REM 跨语言回调（JS 当场调 C# 函数）
%CSC% /nologo /platform:x64 /main:CallbackTest /out:callbacktest.exe Native.cs Shuangtian.cs CallbackTest.cs
if errorlevel 1 goto done
REM Canvas 自定义绘制
%CSC% /nologo /platform:x64 /main:CanvasTest /out:canvastest.exe Native.cs Shuangtian.cs CanvasTest.cs
if errorlevel 1 goto done
REM 阶段 3 控制面
%CSC% /nologo /platform:x64 /main:Stage3Test /out:stage3test.exe Native.cs Shuangtian.cs Stage3Test.cs
if errorlevel 1 goto done
REM 多窗口
%CSC% /nologo /platform:x64 /main:WindowTest /out:windowtest.exe Native.cs Shuangtian.cs WindowTest.cs
if errorlevel 1 goto done
REM 示例（六语言同一份界面）
REM 示例：headless 与真窗口各一个，再由 example.exe 分派
%CSC% /nologo /platform:x64 /main:ExampleDemo /out:example-headless.exe Native.cs Shuangtian.cs Wave.cs ExampleDemo.cs
if errorlevel 1 goto done
%CSC% /nologo /platform:x64 /main:ExampleWindow /out:example-window.exe Native.cs Shuangtian.cs Wave.cs ExampleWindow.cs
if errorlevel 1 goto done
%CSC% /nologo /platform:x64 /main:Example /out:example.exe Native.cs Shuangtian.cs Example.cs
:done
echo build_exit=%ERRORLEVEL%
