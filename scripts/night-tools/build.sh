#!/bin/bash
# sync + build the image; prints BUILD-OK or the errors; exit 1 on failure
# (VARIANT=user RELEASE=1 ADB_KEY=none: the release)
set -o pipefail
cd "$(dirname "$0")/../.." || exit 1
scripts/sync-tree.sh 2>&1 | tail -1 | cut -c1-70 || exit 1
L=$(scripts/remote-build.sh lineage_cezanne-cp2a-${VARIANT:-userdebug} | tail -1) || exit 1
until [ "$(scripts/buildpc.sh "grep -a -c -E 'BUILD-OK|BUILD-FAILED' $L")" != 0 ]; do sleep 20; done
if scripts/buildpc.sh "grep -a -q 'BUILD-OK' $L"; then echo BUILD-OK; else echo BUILD-FAILED; scripts/buildpc.sh "grep -a -n -E ' error: |FAILED: ' -A5 $L | head -30 | cut -c1-240"; exit 1; fi
