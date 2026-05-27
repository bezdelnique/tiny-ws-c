# Tiny C Web Server

Minimal HTTP server in C with two routes:

- `GET /` returns an HTML page with a prefilled textarea and submit button.
- `POST /post` reads request body and prints it to server stdout.

## Architecture

- Single-process cooperative green-thread runtime (stackless coroutine style).
- Non-blocking sockets for listener and clients.
- `epoll`-driven scheduler wakes tasks when fds become readable/writable.
- One request per connection in this iteration (`Connection: close`).

## Build And Run (Linux)

```bash
gcc -O2 -Wall -Wextra -std=c11 server.c -o tiny_server
./tiny_server
```

Open in browser:

`http://localhost:8080/`

## Build And Run (Docker)

Build image:

```bash
docker build -t tiny-c-server-test .
```

Run test suite inside container:

```bash
docker run --rm tiny-c-server-test
```

Run server for browser testing from Windows host:

```bash
docker run --rm -p 8080:8080 --entrypoint /app/tiny_server tiny-c-server-test
```

Then open:

`http://localhost:8080/`

## Quick Curl Checks

```bash
curl -i http://localhost:8080/
curl -i -X POST http://localhost:8080/post -d "hello from curl"
```
