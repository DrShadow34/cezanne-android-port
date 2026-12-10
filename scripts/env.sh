# Sourced by the scripts: the local setup, read from scripts/local.env next
# to this file (not in git; copy local.env.example and fill it in).
#   BUILD_HOST      ssh destination of the build PC (user@host)
#   BUILD_SSH_OPTS  extra ssh options for it (a bash array: port, key, ...)
#   P               the project directory on the build PC (the LineageOS
#                   checkout is $P/lineage); buildpc.sh exports it there
#   PORT            a checkout of the kernel port (cezanne-linux-port);
#                   default: next to this repository
#   PHONE_SSH       a script that runs a command on the phone's Linux system
#                   (Arch / rescue) over ssh, as the kernel port's arch-ssh.sh
#   ADB_SERIAL      the phone's adb serial (night-tools only)
#   BACKUP_DIR      where backup-phone.sh stores backups on the build PC
_env_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
if [[ -f $_env_dir/local.env ]]; then
	. "$_env_dir/local.env"
else
	echo "$_env_dir/local.env is missing: copy local.env.example there and fill it in" >&2
	exit 1
fi
PORT=${PORT:-$(cd "$_env_dir/../.." && pwd)/cezanne-linux-port}
unset _env_dir
