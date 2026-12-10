#!/usr/bin/env bash
# Builds LineageOS 24 (Android 17) for the Redmi K30 Ultra (cezanne) on this
# machine (Linux x86-64 with LineageOS's build packages; see README.md):
#   checkout  the LineageOS 24.0 checkout (repo), when there is none yet
#   kernel    the Android kernel: cezanne-linux-port + kernel/
#   mesa      Mesa (Panfrost, PanVK) and the Android NDK the next parts use
#   camera    libcamera and the camera engine
#   video     the VA-API video decoder
#   ai        the APU runtime (CPython, numpy, the networks)
#   face      face unlock's runtime and models (downloads)
#   voice     the call noise filter's source (download)
#   sync      the device tree, patches/ and the parts into the checkout
#   android   the LineageOS build: boot.img and super.img
# usage: ./build.sh [step...]          (default: all, in this order)
# Settings (environment):
#   WORK        work directory, ~350 GB free (default: ./out/work); the
#               checkout goes to $WORK/lineage unless LINEAGE names another
#   STOCK_BOOT  boot.img of the MIUI fastboot ROM (default:
#               $WORK/stock/boot.img): lk needs its DTB section
#   FIRMWARE    the phone's firmware: vendor-firmware/ and vendor-thh/thh/
#               (default: $WORK/firmware; see README.md)
#   PORT        cezanne-linux-port checkout (default: ../cezanne-linux-port,
#               cloned from GitHub when missing); PORT_REV its commit
#   VARIANT     userdebug (default) or user
# Bring-up only: ADB_KEY=<adbkey.pub> (adb trusts it), ADB_INSECURE=1 (adb
# without authorisation), RESCUE_RAMDISK (kernel/build.sh), RELEASE=1
# (scripts/sync-tree.sh).
# Each step logs to $WORK/logs/<step>.log; ./flash.sh installs the result.
set -euo pipefail
TOP=$(cd "$(dirname "$0")" && pwd)
WORK=${WORK:-$TOP/out/work}
mkdir -p "$WORK/logs" && WORK=$(cd "$WORK" && pwd)
LINEAGE=${LINEAGE:-$WORK/lineage}
STOCK_BOOT=${STOCK_BOOT:-$WORK/stock/boot.img}
FIRMWARE=${FIRMWARE:-$WORK/firmware}
PORT=${PORT:-$(dirname "$TOP")/cezanne-linux-port}
PORT_REV=${PORT_REV:-f6c3dfc}
VARIANT=${VARIANT:-userdebug}
STEPS=(checkout kernel mesa camera video ai face voice sync android)
(( $# )) && STEPS=("$@")

log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*"; }
fail() { log "$*" >&2; echo "BUILD-FAILED"; exit 1; }
need() {	# need <file or dir> <what it is>
	[[ -e $1 ]] || fail "missing $1: $2 (see README.md)"
}
run() {	# run <step> <command...>: the command's output goes to the step's log
	local step=$1 l=$WORK/logs/$1.log rc
	shift
	log "$step: started, log in $l"
	# a subshell outside any condition, so that set -e holds in it
	set +e
	( set -e; "$@" ) > "$l" 2>&1
	rc=$?
	set -e
	if (( rc )); then
		tail -n 30 "$l" >&2
		fail "$step: failed, log in $l"
	fi
	log "$step: done"
}

# the kernel port at PORT_REV (cloned when missing, fetched when the commit
# is not there)
port() {
	if [[ ! -d $PORT/.git ]]; then
		log "cloning cezanne-linux-port into $PORT"
		git clone -q https://github.com/DrShadow34/cezanne-linux-port "$PORT"
	fi
	git -C "$PORT" rev-parse -q --verify "$PORT_REV^{commit}" > /dev/null || git -C "$PORT" fetch -q origin
	REV=$(git -C "$PORT" rev-parse --short=12 "$PORT_REV^{commit}")
}

checkout() {
	local repo
	repo=$(command -v repo || echo "$WORK/bin/repo")
	if [[ ! -x $repo ]]; then
		mkdir -p "$WORK/bin"
		curl -fsSL -o "$WORK/bin/repo" https://storage.googleapis.com/git-repo-downloads/repo
		chmod +x "$WORK/bin/repo"
	fi
	mkdir -p "$LINEAGE" && cd "$LINEAGE"
	"$repo" init -u https://github.com/LineageOS/android.git -b lineage-24.0 --git-lfs --depth=1 --no-clone-bundle
	"$repo" sync -c -j"$(nproc)" --no-tags --no-clone-bundle --optimized-fetch --retry-fetches=5
}

android() {
	ulimit -n 65536 2>/dev/null || true
	[[ ${ADB_INSECURE:-0} == 1 ]] && export WITH_ADB_INSECURE=true
	if command -v ccache > /dev/null; then
		export USE_CCACHE=1 CCACHE_EXEC=$(command -v ccache) CCACHE_DIR=$WORK/ccache
		ccache -M "${CCACHE_SIZE:-50G}" > /dev/null
	fi
	cd "$LINEAGE"
	set +u
	source build/envsetup.sh
	lunch "lineage_cezanne-cp2a-$VARIANT"
	set -u
	m
}

for step in "${STEPS[@]}"; do
	case $step in
	checkout)
		if [[ -d $LINEAGE/.repo ]]; then
			log "checkout: $LINEAGE is there (not synced again: the patches are made for its revisions)"
		else
			run checkout checkout
		fi ;;
	kernel)
		need "$STOCK_BOOT" "the MIUI fastboot ROM's boot.img"
		port
		run kernel bash "$TOP/kernel/build.sh" "$WORK" "$PORT" "$REV" "$STOCK_BOOT" ;;
	mesa|video|ai)
		port
		run $step bash "$TOP/$step/build.sh" "$WORK" "$PORT" "$REV" ;;
	camera)
		port
		need "$LINEAGE/external/zstd" "the LineageOS checkout"
		run camera bash "$TOP/camera/build.sh" "$WORK" "$PORT" "$REV" "$LINEAGE" ;;
	face|voice)
		run $step bash "$TOP/$step/fetch.sh" "$WORK" ;;
	sync)
		need "$STOCK_BOOT" "the MIUI fastboot ROM's boot.img"
		need "$FIRMWARE/vendor-firmware" "the phone's vendor firmware"
		need "$FIRMWARE/vendor-thh/thh" "the phone's TEE apps"
		port
		run sync bash "$TOP/scripts/sync-tree.sh" "$WORK" "$LINEAGE" "$STOCK_BOOT" "$FIRMWARE" "$REV" ;;
	android)
		need "$LINEAGE/build/envsetup.sh" "the LineageOS checkout"
		run android android ;;
	*)
		fail "unknown step $step (steps: checkout kernel mesa camera video ai face voice sync android)" ;;
	esac
done
if [[ " ${STEPS[*]} " == *" android "* ]]; then
	log "images: $LINEAGE/out/target/product/cezanne/{boot,super}.img; ./flash.sh installs them"
fi
echo "BUILD-OK"
