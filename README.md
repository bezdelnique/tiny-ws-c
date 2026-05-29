# Tiny C Web Server

Minimal HTTP server in C with two routes:

- `GET /` returns an HTML page with a prefilled textarea and submit button.
- `POST /post` reads request body and prints it to server stdout.

## Architecture

- Single-process event loop using Linux `epoll` (level-triggered).
- Non-blocking listener and client sockets.
- Per-connection read/write state machine buffers request bytes and writes responses incrementally.
- One request per connection in this iteration (`Connection: close`).

## Connection State Machine

```text
                    +----------------------+
                    |  epoll: listener fd  |
                    |      EPOLLIN         |
                    +----------+-----------+
                               |
                               v
                    +----------------------+
                    | ACCEPTED             |
                    | set O_NONBLOCK       |
                    | epoll add: EPOLLIN   |
                    +----------+-----------+
                               |
                               v
                    +----------------------+
                    | READING              |
                    | recv() until EAGAIN  |
                    +----+------------+----+
                         |            |
          request ready  |            | client closed / fatal read error
                         v            v
               +----------------+   +----------------------+
               | ROUTE+BUILD    |   | CLOSED               |
               | prepare reply  |   | epoll del + close fd |
               +-------+--------+   +----------------------+
                       |
                       v
             +------------------------+
             | WRITING                |
             | epoll mod: EPOLLOUT    |
             | send() until EAGAIN    |
             +-----------+------------+
                         |
          response fully sent / fatal write error
                         v
               +----------------------+
               | CLOSED               |
               | epoll del + close fd |
               +----------------------+
```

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

## Q&A

Q: What does `signal(SIGPIPE, SIG_IGN);` do?

A: It tells the process to ignore `SIGPIPE`. Normally, writing to a closed pipe/socket can raise `SIGPIPE` and terminate the process. With `SIG_IGN`, the write call fails with an error (typically `EPIPE`) instead, so the server can handle it safely.
