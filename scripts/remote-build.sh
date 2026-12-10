#!/usr/bin/env bash
# Start a LineageOS build on the build PC, detached; prints the log path.
# usage: remote-build.sh <lunch combo> [make goals...]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"   # P: the project directory on the build PC
log=$P/logs/build-$1-$(date +%Y%m%d-%H%M).log
"$HERE/buildpc.sh" "cat > $P/lineage-build.sh && chmod +x $P/lineage-build.sh" < "$HERE/buildpc/lineage-build.sh"
# lowest CPU / IO priority: the build PC is also a desktop in use
"$HERE/buildpc.sh" "RELEASE=${RELEASE:-0} setsid nohup nice -n 19 ionice -c 3 $P/lineage-build.sh $(printf '%q ' "$@") > $log 2>&1 < /dev/null & echo $log"
