#!/usr/bin/env bash
# Package a CMake install staging tree into a release archive.
# Usage: scripts/package-release.sh <stage-dir> <output .tar.gz|.zip>
set -euo pipefail

if [ "$#" -ne 2 ]; then
	echo "usage: $0 <stage-dir> <output.tar.gz|output.zip>" >&2
	exit 2
fi

stage="$1"
output="$2"

if [ ! -d "$stage" ]; then
	echo "error: staging directory not found: $stage" >&2
	exit 1
fi

# Add common documentation/licensing/udev files at the archive root.
for f in README.md COPYING rtl-sdr.rules; do
	if [ -f "$f" ]; then
		cp "$f" "$stage/"
	fi
done

stage_abs="$(cd "$stage" && pwd)"
parent="$(dirname "$stage_abs")"
base="$(basename "$stage_abs")"

out_dir="$(dirname "$output")"
mkdir -p "$out_dir"
out_dir_abs="$(cd "$out_dir" && pwd)"
out_abs="$out_dir_abs/$(basename "$output")"

case "$output" in
	*.zip)
		rm -f "$out_abs"
		(cd "$parent" && zip -qr "$out_abs" "$base")
		;;
	*.tar.gz|*.tgz)
		tar -C "$parent" -czf "$out_abs" "$base"
		;;
	*)
		echo "error: unsupported archive extension: $output (use .tar.gz or .zip)" >&2
		exit 1
		;;
esac

echo "Created $out_abs"
