@echo off
REM Builds a single self-contained Pml3OfflineTool.exe for 64-bit Windows into publish\win-x64
dotnet publish Pml3OfflineTool.csproj -c Release -r win-x64 -o publish\win-x64
if errorlevel 1 exit /b 1
echo.
echo Copy publish\win-x64\Pml3OfflineTool.exe (and the config folder) to the target machine.
