#!/usr/bin/env bash
# The call noise suppression's source on the build PC: RNNoise 0.2 (Xiph, BSD-3;
# the release tarball carries the built-in model, rnnoise_data.c), hash
# pinned. Output: $P/voice/rnnoise/{src,include,COPYING}; sync-tree.sh puts
# it into the checkout next to voice/Android.bp and speech_filter.c.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
"$HERE/../scripts/buildpc.sh" bash -s <<'REMOTE'
set -euo pipefail
D=$P/voice
mkdir -p $D/dl && cd $D/dl
[ -s rnnoise-0.2.tar.gz ] || curl -sfL -o rnnoise-0.2.tar.gz https://github.com/xiph/rnnoise/releases/download/v0.2/rnnoise-0.2.tar.gz
echo "90fce4b00b9ff24c08dbfe31b82ffd43bae383d85c5535676d28b0a2b11c0d37  rnnoise-0.2.tar.gz" | sha256sum -c --quiet
rm -rf $D/rnnoise $D/unpack && mkdir -p $D/rnnoise $D/unpack
tar xzf rnnoise-0.2.tar.gz -C $D/unpack
cp -r $D/unpack/rnnoise-0.2/src $D/unpack/rnnoise-0.2/include $D/unpack/rnnoise-0.2/COPYING $D/rnnoise/
rm -rf $D/unpack
echo "rnnoise 0.2" > $D/rnnoise/source.txt
ls $D/rnnoise
REMOTE
