#!/usr/bin/env bash
# Builds Cezanne Flasher on the build PC (dotnet SDK there): runs the core tests
# against fake adb / fastboot, builds the Windows exe (.NET Framework 4.7.2)
# and saves the package as $P/release/CezanneFlasher-<version>.zip plus the
# unpacked folder beside it. The package has no phone firmware in it.
#   windows-flasher/build.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
BUILDPC=$HERE/../scripts/buildpc.sh
. "$HERE/../scripts/env.sh"   # P: the project directory on the build PC
V=$(sed -n 's|.*<Version>\(.*\)</Version>.*|\1|p' "$HERE/CezanneFlasher.csproj")
tar c -C "$HERE" --exclude=bin --exclude=obj CezanneFlasher.csproj README.txt src tests |
	"$BUILDPC" "rm -rf $P/windows-flasher && mkdir -p $P/windows-flasher && tar x -C $P/windows-flasher"
"$BUILDPC" bash -s -- "$P" "$V" <<'REMOTE'
set -euo pipefail
P=$1 V=$2
W=$P/windows-flasher
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
cd "$W"
nice -n 19 ionice -c 3 dotnet run -c Release --project tests/CoreTests.csproj 2>&1 | tail -n 80
nice -n 19 ionice -c 3 dotnet build -c Release -nologo -v q CezanneFlasher.csproj 2>&1 | grep -E 'warning|error|Build succeeded|Elapsed' | grep -v 'NETSDK1138' || true
EXE=$W/bin/Release/net472/CezanneFlasher.exe
[ -f "$EXE" ] || { echo "no exe" >&2; exit 1; }
D=$P/release/CezanneFlasher-$V
rm -rf "$D" "$D.zip" && mkdir -p "$D"
cp "$EXE" "$D/"
[ -f "$EXE.config" ] && cp "$EXE.config" "$D/"
sed "s|@VERSION@|$V|g" README.txt | sed 's/$/\r/' > "$D/README.txt"
(cd "$P/release" && zip -q -r -X "$(basename "$D").zip" "$(basename "$D")")
ls -la "$D" | tail -n +2 | awk '{print $5, $9}'
ls -la "$D.zip" | awk '{print $5, $9}'; sha256sum "$D.zip"
echo FLASHER-OK
REMOTE
