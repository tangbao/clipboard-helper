#!/bin/bash
# Builds HelperBench and DownloadHost.
#
# Usage: ./Benchmarks/build.sh [macos-dir] [output-dir]
#
# macos-dir is the checkout whose download code goes into DownloadHost: this
# one by default, another one to build the baseline for an A/B run.

set -euo pipefail

BENCH_DIR="$(cd "$(dirname "$0")" && pwd)"
MACOS_DIR="$(cd "${1:-$BENCH_DIR/..}" && pwd)"
OUT_DIR="${2:-$BENCH_DIR/../.build/bench}"
SRC="$MACOS_DIR/Sources/ClipboardHelper"
STAGE="$OUT_DIR/stage"

mkdir -p "$STAGE"
rm -rf "$STAGE/Sources"
cp "$BENCH_DIR/Package.swift" "$STAGE/"
cp -R "$BENCH_DIR/Sources" "$STAGE/Sources"
cp -R "$SRC/Generated" "$STAGE/Sources/HelperBench/Generated"
cp -R "$SRC/Generated" "$STAGE/Sources/DownloadHost/Generated"
for file in SocketServer FrameReader Log FileTransferCoordinator LocalFileChunkServer; do
    # Older checkouts don't have all of them.
    if [ -f "$SRC/$file.swift" ]; then
        cp "$SRC/$file.swift" "$STAGE/Sources/DownloadHost/"
    fi
done

swift build -c release --package-path "$STAGE"
BIN_DIR="$(swift build -c release --package-path "$STAGE" --show-bin-path)"
# Not over the old files: macOS kills a signed binary whose file was changed
# after it had been run.
rm -f "$OUT_DIR/HelperBench" "$OUT_DIR/DownloadHost"
cp "$BIN_DIR/HelperBench" "$BIN_DIR/DownloadHost" "$OUT_DIR/"
echo "Built $OUT_DIR/HelperBench and $OUT_DIR/DownloadHost"
