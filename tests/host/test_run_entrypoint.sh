#!/usr/bin/env bash
set -euo pipefail

run_script="$(realpath "${1:?path to tools/run.sh required}")"
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp/bin" "$tmp/native"
cat >"$tmp/bin/cp" <<'STUB'
#!/usr/bin/env bash
exit 0
STUB
cat >"$tmp/bin/qemu-system-x86_64" <<'STUB'
#!/usr/bin/env bash
exit 0
STUB
chmod +x "$tmp/bin/cp" "$tmp/bin/qemu-system-x86_64"

build="$tmp/build"
status=0
PATH="$tmp/bin:$PATH" TMPDIR="$tmp/native" CHARMOS_BUILD="$build" bash "$run_script" --headless >"$tmp/run.log" 2>&1 || status=$?
[[ -d "$build" && -L "$build/esp" ]] || { cat "$tmp/run.log" >&2; exit 1; }
[[ "$(readlink "$build/esp")" == "$tmp/native/charmos-esp" ]]
if [[ $status -ne 0 ]] && ! grep -qF 'run.sh: OVMF not found' "$tmp/run.log"; then
  cat "$tmp/run.log" >&2
  exit "$status"
fi