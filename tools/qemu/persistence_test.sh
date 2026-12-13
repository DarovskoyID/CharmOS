#!/usr/bin/env bash
set -euo pipefail
build="$1"
work="$build/persistence-work"
mkdir -p "$work"
cat >"$work/init.conf" <<'CONF'
service logd /bin/logd
service lock_test /bin/lock_test
console sh /bin/sh
CONF
puts=(--put "2:/etc/init.conf=$work/init.conf")
for p in init logd sh lock_test; do puts+=(--put "2:/bin/$p=$build/user/user/$p.elf"); done
scratch="$(mktemp "${TMPDIR:-/tmp}/charmos-persist-component-XXXXXX.img")"
link="$build/disk-persistence-test.img.next-$$"
trap 'rm -f -- "$scratch" "$link"' EXIT
"$build/host/tools/mkdisk/mkdisk" "$scratch" 96 --esp 40 --root ext2 --block 4096 "${puts[@]}"
ln -s -- "$scratch" "$link"
mv -Tf -- "$link" "$build/disk-persistence-test.img"
trap - EXIT
