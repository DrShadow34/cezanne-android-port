#!/usr/bin/env bash
# Runs on the build PC: the LineageOS 24.0 checkout in $P/lineage (shallow;
# Google's repo tool in $P/bin). lineage-revisions.txt next to this file
# lists the revision of every project the patches in patches/lineage were
# made against.
set -euo pipefail
P=${P:-$(cd "$(dirname "$0")" && pwd)}
export PATH=$P/bin:$PATH
mkdir -p "$P/lineage" && cd "$P/lineage"
[ -d .repo ] || repo init -u https://github.com/LineageOS/android.git -b lineage-24.0 --git-lfs --depth=1 --no-clone-bundle
repo sync -c -j12 --no-tags --no-clone-bundle --optimized-fetch --retry-fetches=5
echo SYNC-DONE
