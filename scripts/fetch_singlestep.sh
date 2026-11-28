#!/bin/sh
# SingleStepTests/680x0 の 68000 v1 テストデータを取得する（Issue #1）。
#
#   scripts/fetch_singlestep.sh [DEST]
#
# DEST の既定はリポジトリ直下の singlestep-data/（.gitignore 済み）。
# 上流のコミットを UPSTREAM_SHA に固定し、取得後に scripts/singlestep_68000_v1.sha256 と照合する。
# 照合済みのファイルは取り直さない。データはリポジトリに入れない（ライセンス未確認・大容量のため）。
set -eu

UPSTREAM_REPO="SingleStepTests/680x0"
UPSTREAM_SHA="e0d5ece9670205cc84a0101081837deb446f86a3"
SUBDIR="68000/v1"

script_dir=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)
manifest="$script_dir/singlestep_68000_v1.sha256"
dest=${1:-"$repo_root/singlestep-data"}
out_dir="$dest/$SUBDIR"

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
elif command -v shasum >/dev/null 2>&1; then
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
else
    echo "error: sha256sum も shasum も見つからない" >&2
    exit 1
fi

if [ ! -f "$manifest" ]; then
    echo "error: manifest が無い: $manifest" >&2
    exit 1
fi

mkdir -p "$out_dir"
base_url="https://raw.githubusercontent.com/$UPSTREAM_REPO/$UPSTREAM_SHA/$SUBDIR"

fetched=0
skipped=0
while read -r expected name; do
    [ -n "$name" ] || continue
    file="$out_dir/$name"
    if [ -f "$file" ] && [ "$(sha256 "$file")" = "$expected" ]; then
        skipped=$((skipped + 1))
        continue
    fi
    echo "fetch $name"
    curl -fsSL --retry 3 -o "$file.part" "$base_url/$name"
    actual=$(sha256 "$file.part")
    if [ "$actual" != "$expected" ]; then
        rm -f "$file.part"
        echo "error: sha256 不一致: $name (expected $expected, got $actual)" >&2
        exit 1
    fi
    mv "$file.part" "$file"
    fetched=$((fetched + 1))
done < "$manifest"

echo "done: fetched=$fetched skipped=$skipped dir=$out_dir"
