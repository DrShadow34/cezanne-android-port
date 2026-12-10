#!/usr/bin/env bash
# ssh to the build PC (BUILD_HOST, BUILD_SSH_OPTS: scripts/local.env); a
# command run there sees P, the project directory on it.
# usage: buildpc.sh [command...]
. "$(dirname "$0")/env.sh"
SSH=(ssh "${BUILD_SSH_OPTS[@]}" -o ConnectTimeout=8 -o BatchMode=yes -o ServerAliveInterval=30 "$BUILD_HOST")
[[ $# -eq 0 ]] && exec "${SSH[@]}"
exec "${SSH[@]}" "export P=$(printf %q "$P");" "$@"
