#!/usr/bin/env bash

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

PORT="${PORT:-55051}"
SERVER_LOG="$ROOT_DIR/build/capacity-test-server.log"

if [[ ! -x build/fire || ! -x build/net-capacity-test ]]; then
    echo "Сначала выполните make."
    exit 1
fi

./build/fire \
    --map data/map_big_01.map \
    --conditions data/conditions.conf \
    --seed 42 \
    --listen 127.0.0.1 "$PORT" \
    --delay 1000 \
    --quiet >"$SERVER_LOG" 2>&1 &

SERVER_PID=$!

cleanup() {
    if kill -0 "$SERVER_PID" 2>/dev/null; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
}

trap cleanup EXIT

started=0

for _ in $(seq 1 100); do
    if grep -q "TCP-сервер событий запущен" "$SERVER_LOG"; then
        started=1
        break
    fi

    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        cat "$SERVER_LOG"
        exit 1
    fi

    sleep 0.05
done

if [[ "$started" -ne 1 ]]; then
    cat "$SERVER_LOG"
    echo "Сервер не запустился."
    exit 1
fi

./build/net-capacity-test 127.0.0.1 "$PORT"

wait "$SERVER_PID"
trap - EXIT

echo "Тест ёмкости сервера успешно завершён."