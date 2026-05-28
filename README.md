# Tiny C Web Server

Minimal HTTP server in C with two routes:

- `GET /` returns an HTML page with a prefilled textarea and submit button.
- `POST /post` reads request body and prints it to server stdout.

## Architecture

- Single-process event loop.
- Non-blocking sockets for listener and clients.
- `select()` wakes sockets when they are readable/writable.
- Fixed-capacity client slots (`MAX_CLIENTS = 100`) tracked by slot index, not by raw fd value.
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

## Q&A From Refactor Discussion

Q: `What guarantees that the program does not go out of range?`
`clients[fd].fd = fd;`
`clients[fd].header_end = -1;`

A: With slot-based storage we no longer write `clients[fd]`. We assign accepted sockets into a validated slot (`0..MAX_CLIENTS-1`) and write `clients[slot]`. This removes fd-based array indexing risk.

Q: `If MAX_CLIENTS is less than FD_SETSIZE, won't this go out of range?`

A: Correct for fd-indexed designs. That is why this code was refactored to slot indexing (`clients[slot]`) and no longer depends on `MAX_CLIENTS == FD_SETSIZE`.

Q: `Does FD_SETSIZE come from the operating system?`

A: It is mostly a compile-time constant from C library headers used by `select()` macros, not a runtime OS value. OS fd limits are separate.

Q: `Are FD_ZERO, FD_SET, and FD_ISSET part of the select() API? They look ugly.`

A: Yes, those macros are the standard `select()` interface from `<sys/select.h>`.

Q: `Why is maxfd needed?`

A: `select(maxfd + 1, ...)` scans fds in range `0..maxfd`. If `maxfd` is too small, readiness on higher fds is missed; if larger than needed, extra scanning is done.
