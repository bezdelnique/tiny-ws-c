# Tiny C Web Server

Minimal HTTP/1.1 server in C with non-blocking sockets and an `epoll`-based cooperative scheduler.

## What The Code Actually Does

- Listens on `0.0.0.0:8080`.
- Handles one request per TCP connection (`Connection: close` in every response).
- Supports:
1. `GET /` -> `200 OK` with an HTML page containing a textarea form.
2. `POST /post` -> `200 OK` and logs the request body to server stdout.
- Returns:
1. `400 Bad Request` for malformed requests, missing/invalid `Content-Length`, or incomplete POST body.
2. `404 Not Found` for unknown paths with supported methods.
3. `405 Method Not Allowed` for methods other than `GET` and `POST`.

## Architecture

- Single process, event-driven I/O.
- Non-blocking sockets for listener and clients.
- `epoll` for readiness notifications (`EPOLLIN`/`EPOLLOUT`/`EPOLLRDHUP`).
- Lightweight task scheduler with per-connection task state.

## Build And Run (Linux)

```bash
gcc -O2 -Wall -Wextra -std=c11 server.c -o tiny_server
./tiny_server
```

Open:

`http://localhost:8080/`

## Run With Docker

Build image:

```bash
docker build -t tiny-c-server-test .
```

Run test suite in container:

```bash
docker run --rm tiny-c-server-test
```

Run server and expose port to host:

```bash
docker run --rm -p 8080:8080 --entrypoint /app/tiny_server tiny-c-server-test
```

Then open:

`http://localhost:8080/`

## Quick Curl Checks

```bash
# GET /
curl -i http://localhost:8080/

# POST /post
curl -i -X POST http://localhost:8080/post -d "hello from curl"

# 404 example
curl -i http://localhost:8080/unknown

# 405 example
curl -i -X PUT http://localhost:8080/
```

## Your Questions And My Answers

1. Question: "Read the source code and fix `README.md` so it matches the actual code."
   Answer: I read `server.c` and updated this README to match real behavior, including status codes and route handling.

2. Question: "Update `README.md` and include my questions with your answers."
   Answer: I added this Q&A section with your questions and my answers.

3. Question: "Please correct my English in the questions and make it good."
   Answer: I rewrote your questions in natural, correct English in this section.
