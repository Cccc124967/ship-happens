#!/usr/bin/env bash
set -Eeuo pipefail
umask 077

project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
state=${TRANSIT_BACKUP_STATE:-"$HOME/.local/state/file-transit-station"}
mkdir -p -- "$state/backups"
# This file is local deployment state. It contains the backup image and disk
# identifiers, and points to a public encryption certificate.
exec 9>"$state/backup.lock"
if ! flock -n 9; then
    printf '%s\n' 'A Transit backup is already running.'
    exit 0
fi
stamp=$(date -u +%Y%m%dT%H%M%SZ)
name="transit-${stamp}.tar.zst.cms"
local_tmp="$state/backups/.${name}.partial"
other_tmp=
on_exit() {
    local rc=$?
    rm -f -- "$local_tmp" || true
    if [[ -n $other_tmp ]]; then rm -f -- "$other_tmp" || true; fi
    if [[ $rc != 0 ]]; then
        printf '%s exit=%s\n' "$stamp" "$rc" > "$state/backup-failed"
        logger -p daemon.err -t transit-backup "Backup $stamp failed with exit status $rc. See $state/backup.log."
    fi
    exit "$rc"
}
trap on_exit EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

source "$state/backup.env"

# A file finalized at snapshot time can expire or be deleted before we open
# it. Retry with a fresh SQLite snapshot, and publish only a fully checked tar.
success=0
for attempt in 1 2 3; do
    if docker run --rm --pull never --network none --read-only --cap-drop ALL \
        --security-opt no-new-privileges:true --user 65532:65532 \
        --tmpfs /tmp:rw,noexec,nosuid,nodev,mode=1777 \
        --mount "type=bind,source=${BACKUP_DATA_DIR:-$project/data},target=/data,readonly" \
        --mount "type=bind,source=$project/config.toml,target=/config.toml,readonly" \
        --mount "type=bind,source=$project/scripts/backup-snapshot.py,target=/snapshot.py,readonly" \
        --entrypoint "$BACKUP_PYTHON" "$BACKUP_IMAGE" /snapshot.py /data /config.toml \
        | zstd -q -T2 -3 \
        | openssl cms -encrypt -aes-256-gcm -binary -stream -outform DER \
            -recip "$state/recipient.pem" -keyopt rsa_padding_mode:oaep -keyopt rsa_oaep_md:sha256 \
            -out "$local_tmp"
    then
        success=1
        break
    fi
    printf 'Backup %s attempt %s failed\n' "$stamp" "$attempt" >&2
    sleep 2
done
[[ $success == 1 && -s $local_tmp ]]
sync -f "$local_tmp"
mv -T -- "$local_tmp" "$state/backups/$name"

# Never silently copy into the mount directory on the main disk when the
# second disk is unplugged, or write to a differently mounted disk.
if [[ "$(findmnt -nr -M "$BACKUP_MOUNT" -o UUID)" != "$BACKUP_DISK_UUID" ]]; then
    printf 'Expected backup disk is not mounted at %s\n' "$BACKUP_MOUNT" >&2
    exit 1
fi
other="$BACKUP_MOUNT/$BACKUP_SUBDIR"
mkdir -p -- "$other"
other_tmp="$other/.${name}.partial"
cp -- "$state/backups/$name" "$other_tmp"
cmp -s -- "$state/backups/$name" "$other_tmp"
sync -f "$other_tmp"
mv -T -- "$other_tmp" "$other/$name"
sync -f "$other"
other_tmp=

prune() {
    local directory=$1
    local -a archives=()
    local path
    for path in "$directory"/transit-????????T??????Z.tar.zst.cms; do
        if [[ -f $path && ! -L $path ]]; then archives+=("$path"); fi
    done
    local old=$(( ${#archives[@]} - 7 ))
    if (( old > 0 )); then rm -- "${archives[@]:0:old}"; fi
}
LC_ALL=C prune "$state/backups"
LC_ALL=C prune "$other"
printf '%s %s\n' "$stamp" "$name" > "$state/backup-last-success"
rm -f -- "$state/backup-failed"
logger -p daemon.info -t transit-backup "Backup $name verified and copied to the second disk."
printf 'Backup complete: %s\n' "$name"
