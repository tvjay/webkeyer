@echo off
rem Builds WebKeyerTester.exe with the C# compiler that comes with Windows (.NET Framework 4); no SDK needed.
setlocal
set CSC=%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe
if not exist "%CSC%" set CSC=%WINDIR%\Microsoft.NET\Framework\v4.0.30319\csc.exe
"%CSC%" /nologo /target:winexe /optimize+ /out:"%~dp0WebKeyerTester.exe" /r:System.Windows.Forms.dll /r:System.Drawing.dll /r:System.Web.Extensions.dll "%~dp0WebKeyerTester.cs"
if errorlevel 1 (echo Build failed & exit /b 1)
echo Built %~dp0WebKeyerTester.exe
