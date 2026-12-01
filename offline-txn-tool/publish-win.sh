#!/bin/sh
# Builds a single self-contained Pml3OfflineTool.exe for 64-bit Windows (can be run on macOS / Linux)
set -e
cd "$(dirname "$0")"
dotnet publish Pml3OfflineTool.csproj -c Release -r win-x64 -o publish/win-x64
echo
echo "Copy publish/win-x64/Pml3OfflineTool.exe (and the config folder) to the target machine."
