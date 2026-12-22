#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CALX_BIN="${CALX_BIN:-calx}"
mkdir -p dist
"$CALX_BIN" build --plugin --release lss.calx -o dist/liblss.so

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/native"
cp plugin.toml "$STAGE/plugin.toml"
cp dist/liblss.so "$STAGE/native/linux-x64.so"

ARCHIVE="$ROOT/dist/lss.calcite"
rm -f "$ARCHIVE"

python3 - "$STAGE" "$ARCHIVE" <<'PY'
import os, sys, zipfile
stage, archive = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    zf.write(os.path.join(stage, "plugin.toml"), "plugin.toml")
    zf.write(os.path.join(stage, "native/linux-x64.so"), "native/linux-x64.so")
with zipfile.ZipFile(archive, "r") as zf:
    bad = zf.testzip()
    if bad is not None:
        raise SystemExit(f"corrupt zip member: {bad}")
    print("=== Archive contents ===")
    for name in zf.namelist():
        print(name)
    print("=== plugin.toml ===")
    print(zf.read("plugin.toml").decode("utf-8"), end="")
PY

echo "Built: $ARCHIVE ($(stat -c%s "$ARCHIVE") bytes)"
