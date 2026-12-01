#!/bin/sh
# Downloads the SingleStepTests 68000 v1 suite (pinned commit) for `make test-m68k-suite`.
set -eu
COMMIT=e0d5ece9670205cc84a0101081837deb446f86a3
DEST="${1:-.claude-tmp/m68k-tests}"
BASE="https://raw.githubusercontent.com/SingleStepTests/680x0/$COMMIT/68000/v1"
mkdir -p "$DEST"
curl -sS -f -A "curl-client" "https://api.github.com/repos/SingleStepTests/680x0/contents/68000/v1?ref=$COMMIT" \
  | sed -n 's/^ *"name": "\(.*\.json\.gz\)",$/\1/p' > "$DEST/files.txt"
[ -s "$DEST/files.txt" ] || { echo "fetch_m68k_tests: could not list suite files" >&2; exit 1; }
while read -r f; do
  [ -s "$DEST/$f" ] || curl -sS -f -A "curl-client" -o "$DEST/$f" "$BASE/$f"
done < "$DEST/files.txt"
echo "fetched $(wc -l < "$DEST/files.txt" | tr -d ' ') files into $DEST"
