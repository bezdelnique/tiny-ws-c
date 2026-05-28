#!/usr/bin/env sh
set -eu

cd /app

echo "[1/4] Compiling server.c"
gcc -O2 -Wall -Wextra -std=c11 -pthread server.c -o tiny_server

echo "[2/4] Starting server"
./tiny_server > server.log 2>&1 &
SERVER_PID=$!
trap 'kill "$SERVER_PID" 2>/dev/null || true' EXIT
sleep 1

echo "[3/4] Testing GET /"
GET_RESP="$(curl -sS -i --max-time 5 http://127.0.0.1:8080/)"
printf "%s" "$GET_RESP" | grep -q "HTTP/1.1 200 OK"
printf "%s" "$GET_RESP" | grep -q "<textarea"

echo "[4/4] Testing POST /post"
POST_BODY="hello from docker test"
POST_RESP="$(curl -sS -i --max-time 5 -X POST http://127.0.0.1:8080/post -d "$POST_BODY")"
printf "%s" "$POST_RESP" | grep -q "HTTP/1.1 200 OK"
printf "%s" "$POST_RESP" | grep -q "Received your POST body"

sleep 1
echo
echo "===== server.log ====="
cat server.log
echo "===== end server.log ====="
echo
echo "All tests passed."
