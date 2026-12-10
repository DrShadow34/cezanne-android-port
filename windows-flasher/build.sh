#!/usr/bin/env bash
# Builds Cezanne Flasher with the .NET SDK (on Linux too: the Windows exe
# targets .NET Framework 4.7.2 through its reference assemblies): runs the
# core tests against fake adb / fastboot, builds the exe and packs
# out/CezanneFlasher-<version>.zip (next to this script) with the README.
# The package has no phone firmware in it.
# usage: windows-flasher/build.sh
set -euo pipefail
W=$(cd "$(dirname "$0")" && pwd)
V=$(sed -n 's|.*<Version>\(.*\)</Version>.*|\1|p' "$W/CezanneFlasher.csproj")
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
cd "$W"
dotnet run -c Release --project tests/CoreTests.csproj 2>&1 | tail -n 80
dotnet build -c Release -nologo -v q CezanneFlasher.csproj 2>&1 | grep -E 'warning|error|Build succeeded|Elapsed' | grep -v 'NETSDK1138' || true
EXE=$W/bin/Release/net472/CezanneFlasher.exe
[ -f "$EXE" ] || { echo "no exe" >&2; exit 1; }
D=$W/out/CezanneFlasher-$V
rm -rf "$D" "$D.zip" && mkdir -p "$D"
cp "$EXE" "$D/"
[ -f "$EXE.config" ] && cp "$EXE.config" "$D/"
sed "s|@VERSION@|$V|g" README.txt | sed 's/$/\r/' > "$D/README.txt"
(cd "$W/out" && zip -q -r -X "$(basename "$D").zip" "$(basename "$D")")
ls -la "$D.zip" | awk '{print $5, $9}'; sha256sum "$D.zip"
echo FLASHER-OK
