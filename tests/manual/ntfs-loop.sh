#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run as a normal user. Without two mounted NTFS directories, use loop images.
# Usage: tests/manual/ntfs-loop.sh [cli [mounted-ntfs-a mounted-ntfs-b]]
set -euo pipefail
die() { echo "$*" >&2; exit 1; }
(( EUID != 0 )) || die "Run as a regular user."
(( $# == 0 || $# == 1 || $# == 3 )) || die "Expected a CLI path and optionally two drives."
CLI=${1:-"$(cd "$(dirname "$0")/../.." && pwd)/build/steam-library-mover-cli"}
[[ -x "$CLI" ]] || die "CLI not found: $CLI"
unset SLM_MOUNTINFO_FILE
ROOT=$(mktemp -d "$HOME/.slm-ntfs.XXXXXXXX")
STEAM="$ROOT/steam"
export SLM_STATE_DIR="$ROOT/state"
LIB_A="" LIB_B=""
cleanup() {
    local dir
    for dir in "$LIB_A" "$LIB_B"; do
        if [[ -n $dir && $dir == */.slm-test.* ]]; then
            rm -rf --one-file-system -- "$dir"
        fi
    done
    for dir in "$ROOT/a" "$ROOT/b"; do
        if [[ -d $dir ]] && mountpoint -q "$dir"; then
            sudo umount "$dir" || { echo "Unmount failed. Preserved $ROOT" >&2; exit 1; }
        fi
        # A still-mounted directory cannot be removed with rmdir.
        if [[ -d $dir ]]; then rmdir "$dir" || exit 1; fi
    done
    rm -rf --one-file-system -- "$ROOT"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
case $(findmnt -n -o FSTYPE -T "$ROOT") in
    ext4|btrfs|xfs|f2fs|zfs) ;;
    *) die "Use a persistent Linux filesystem for HOME." ;;
esac
if (( $# == 3 )); then
    A=$(realpath -e -- "$2")
    B=$(realpath -e -- "$3")
    for drive in "$A" "$B"; do
        [[ -d $drive && -w $drive ]] || die "Drive is unavailable."
        case $(findmnt -n -o FSTYPE -T "$drive") in
            ntfs|ntfs3|fuseblk) ;;
            *) die "Expected an NTFS drive." ;;
        esac
    done
    [[ $(stat -c %d "$A") != "$(stat -c %d "$B")" ]] || die "Choose distinct filesystems."
else
    command -v mkfs.ntfs >/dev/null || die "Install ntfs-3g for loop testing."
    A="$ROOT/a"
    B="$ROOT/b"
    for drive in "$A" "$B"; do
        mkdir "$drive"
        truncate -s 2G "$drive.img"
        mkfs.ntfs -F -q "$drive.img"
        sudo mount -t ntfs-3g -o "loop,uid=$(id -u),gid=$(id -g),umask=022" "$drive.img" "$drive"
    done
fi
LIB_A=$(mktemp -d "$A/.slm-test.XXXXXXXX")
LIB_B=$(mktemp -d "$B/.slm-test.XXXXXXXX")
mkdir -p "$STEAM/steamapps/compatdata/999999/pfx" "$STEAM/steamapps/common" \
         "$LIB_A/steamapps/common/Test Game" "$LIB_A/steamapps/common/Keep A" \
         "$LIB_A/steamapps/shadercache/999999" "$LIB_B/steamapps/common/Keep B"
ln -s "$STEAM/steamapps/compatdata" "$LIB_A/steamapps/compatdata"
ln -s "$STEAM/steamapps/compatdata" "$LIB_B/steamapps/compatdata"
printf 'game payload\n' > "$LIB_A/steamapps/common/Test Game/game.dat"
printf 'keep-a\n'       > "$LIB_A/steamapps/common/Keep A/keep.dat"
printf 'keep-b\n'       > "$LIB_B/steamapps/common/Keep B/keep.dat"
printf 'prefix data\n'  > "$STEAM/steamapps/compatdata/999999/pfx/system.reg"
printf 'shader\n'       > "$LIB_A/steamapps/shadercache/999999/cache.bin"
printf '"AppState"\n{\n    "appid" "999999"\n    "name" "Test Game"\n    "StateFlags" "4"\n    "installdir" "Test Game"\n    "SizeOnDisk" "13"\n}\n' \
    > "$LIB_A/steamapps/appmanifest_999999.acf"
vdf_lib() { printf '    "%s"\n    {\n        "path" "%s"\n        "label" "%s"\n        "apps" { %s }\n    }\n' "$@"; }
{ printf '"libraryfolders"\n{\n'; vdf_lib 0 "$STEAM" "" ""; vdf_lib 1 "$LIB_A" "ntfs A" '"999999" "13"'; vdf_lib 2 "$LIB_B" "ntfs B" ""; printf '}\n'; } \
    > "$STEAM/steamapps/libraryfolders.vdf"

assert_app_at() {
    local dst=$1 src=$2
    [[ -f "$dst/steamapps/appmanifest_999999.acf" && ! -e "$src/steamapps/appmanifest_999999.acf" ]] || die "Manifest check failed"
    [[ "$(cat "$dst/steamapps/common/Test Game/game.dat")" == "game payload" && ! -e "$src/steamapps/common/Test Game" ]] || die "Game payload check failed"
    [[ $(cat "$dst/steamapps/shadercache/999999/cache.bin") == shader ]]
    [[ ! -e "$src/steamapps/shadercache/999999" ]]
    [[ $(cat "$STEAM/steamapps/compatdata/999999/pfx/system.reg") == "prefix data" ]]
    [[ $(cat "$LIB_A/steamapps/common/Keep A/keep.dat") == keep-a ]]
    [[ $(cat "$LIB_B/steamapps/common/Keep B/keep.dat") == keep-b ]]
}
move_game() {
    local args=(--steam-root "$STEAM" --appid 999999 --to "$1" --allow-ntfs)
    "$CLI" plan "${args[@]}"
    "$CLI" move "${args[@]}" --yes
    assert_app_at "$1" "$2"
}
move_game "$LIB_B" "$LIB_A"
move_game "$LIB_A" "$LIB_B"
echo "NTFS round trip passed."
