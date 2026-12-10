#!/usr/bin/env bash
# Runs on the build PC: build in the LineageOS checkout.
# usage: lineage-build.sh <lunch combo> [make goals...]
# Ends with BUILD-OK or BUILD-FAILED <rc> (for log watchers).
set -euo pipefail
P=${P:-$(cd "$(dirname "$0")" && pwd)}   # copied to $P/lineage-build.sh by remote-build.sh
combo=$1; shift
trap 'echo "BUILD-FAILED $?"' ERR
ulimit -n 65536
# bring-up builds: adb root (Lineage's userdebug is not debuggable without
# it) and no adb authorisation; RELEASE=1 builds without
[[ ${RELEASE:-0} == 1 ]] || export WITH_ADB_INSECURE=true
# project-local ccache: the system one in ~/.cache is full (5 G)
export USE_CCACHE=1 CCACHE_EXEC=/usr/bin/ccache CCACHE_DIR=$P/ccache
ccache -M 80G >/dev/null
cd "$P/lineage"
set +u
source build/envsetup.sh
lunch "$combo"
set -u
m "$@"
echo BUILD-OK
