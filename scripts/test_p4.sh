#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR=$(git rev-parse --show-toplevel 2>/dev/null || pwd)
IMAGE_NAME="cs214-debian"
PORT="${1:-15000}"

echo "==> Building Docker image ($IMAGE_NAME)..."
docker build -t "$IMAGE_NAME" "$ROOT_DIR"

echo "==> Running P4 build & tests inside Debian container..."
docker run --rm \
  -v "$ROOT_DIR/P4:/src/P4:ro" \
  "$IMAGE_NAME" \
  bash -euo pipefail -c "
    cp -r /src/P4 /tmp/P4
    cd /tmp/P4

    make clean
    make
    make test_nfsd

    TESTDIR=\$(mktemp -d)
    ./nfsd $PORT \"\$TESTDIR\" &
    SERVER_PID=\$!

    cleanup() {
      kill \$SERVER_PID 2>/dev/null || true
      wait \$SERVER_PID 2>/dev/null || true
      rm -rf \"\$TESTDIR\"
    }
    trap cleanup EXIT

    # Give nfsd a moment to bind and listen
    sleep 0.3

    ./test_nfsd $PORT
  "
