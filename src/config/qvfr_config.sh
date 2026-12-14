#!/usr/bin/env bash
# Opens the settings app, qvfr_config.exe, on Linux with Steam Play (Proton):
#
#     bash qvfr_config.sh [arguments for qvfr_config.exe]
#
# The app runs in AMS2's own Proton prefix, with the wine of the Proton build that last ran the game. Steam records that
# build in the prefix's config_info. Another wine, such as the one from the distribution, is a different build: on a
# Proton prefix it can ask to install wine-mono and convert the prefix to its own version.
#
# The script stays next to qvfr_config.exe in x64/qvfr. It looks for the prefix in the Steam library that holds the game
# first, then in every library that Steam lists. Two variables replace what it finds:
#     QVFR_COMPAT_DATA  the game's compatdata folder, the one that holds pfx/ (steamapps/compatdata/1066890)
#     QVFR_WINE         the wine that runs the app
#
# Close the app before you start the game: Proton waits for every program in the prefix to end before the game starts.

set -euo pipefail

readonly appid=1066890

die() {
	printf 'qvfr_config.sh: %s\n' "$@" >&2
	exit 1
}

here=$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")
exe="$here/qvfr_config.exe"
[[ -f $exe ]] || die "qvfr_config.exe is not next to this script, in $here."

# The compatdata folders to try, best first.
candidates() {
	if [[ -n ${QVFR_COMPAT_DATA:-} ]]; then
		printf '%s\n' "$QVFR_COMPAT_DATA"
		return
	fi
	# Steam keeps a game's prefix in the library the game is in: x64/qvfr -> x64 -> game -> common -> steamapps.
	printf '%s\n' "$here/../../../../compatdata/$appid"
	local root vdf lib
	for root in "$HOME/.local/share/Steam" "$HOME/.steam/steam" \
		"$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam" "$HOME/snap/steam/common/.local/share/Steam"; do
		vdf="$root/steamapps/libraryfolders.vdf"
		[[ -r $vdf ]] || continue
		while IFS= read -r lib; do
			printf '%s\n' "$lib/steamapps/compatdata/$appid"
		done < <(sed -nE 's/^[[:space:]]*"path"[[:space:]]+"(.*)"[[:space:]]*$/\1/p' "$vdf")
	done
}

compat=""
looked=()
declare -A seen=()
while IFS= read -r c; do
	c=$(readlink -m -- "$c")
	[[ -z ${seen[$c]:-} ]] || continue
	seen[$c]=1
	looked+=("  $c")
	if [[ -d $c/pfx ]]; then
		compat=$c
		break
	fi
done < <(candidates)
[[ -n $compat ]] || die "AMS2's Proton prefix is not there. Start AMS2 once through Steam, or set QVFR_COMPAT_DATA." \
	"Looked for pfx/ in:" "${looked[@]}"

wine=${QVFR_WINE:-}
if [[ -z $wine ]]; then
	info="$compat/config_info"
	[[ -r $info ]] || die "$info is missing. Start AMS2 once through Steam, which writes its Proton build there."
	# Line 1 is the Proton version. The lines after it are folders inside the Proton build, such as
	# <proton>/files/share/fonts/; older builds have dist/ in place of files/. The last files/ or dist/ in the path is the
	# build's own, so the match is greedy.
	dist=""
	{
		IFS= read -r _ || true
		while IFS= read -r line; do
			if [[ $line =~ ^(/.*/(files|dist))/ ]]; then
				dist=${BASH_REMATCH[1]}
				break
			fi
		done
	} <"$info"
	wine="$dist/bin/wine"
	[[ -n $dist && -x $wine ]] || die "The Proton build that $info names is not there (${dist:-no path in it})." \
		"Start AMS2 once through Steam, which records the current one, or set QVFR_WINE."
fi

export WINEPREFIX="$compat/pfx"
export WINEDEBUG="${WINEDEBUG:--all}"
# Proton starts the game's wineserver with fsync on, and with esync on in the builds that still have it, unless
# PROTON_NO_FSYNC or PROTON_NO_ESYNC is 1. A wine whose flags differ from the wineserver's can refuse to join it, so the
# app takes the same flags. That lets it open while the game runs.
WINEFSYNC=1
WINEESYNC=1
if [[ ${PROTON_NO_FSYNC:-0} == 1 ]]; then WINEFSYNC=0; fi
if [[ ${PROTON_NO_ESYNC:-0} == 1 ]]; then WINEESYNC=0; fi
export WINEFSYNC WINEESYNC
# The app draws with Direct3D 11. Proton copies DXVK into the prefix and makes it native only for the game, in its own
# environment, so do the same here. Without a native copy, wine falls back to its built-in one.
export WINEDLLOVERRIDES="d3d11,dxgi=n,b${WINEDLLOVERRIDES:+;$WINEDLLOVERRIDES}"

printf 'qvfr_config.sh: prefix %s\nqvfr_config.sh: wine %s\n' "$WINEPREFIX" "$wine" >&2
exec "$wine" "$exe" "$@"
