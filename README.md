# Tiny C Web Server

Minimal HTTP server in C with two routes:

- `GET /` returns an HTML page with a prefilled textarea and submit button.
- `POST /post` reads request body and prints it to server stdout.

## Architecture

- Single process with a fixed POSIX thread pool (`THREAD_POOL_SIZE`, currently `8`).
- Main thread accepts connections and pushes `client_fd` values into a bounded circular queue (`CLIENT_QUEUE_CAPACITY`, currently `64`).
- Worker threads block on `queue_pop`, then handle one full request per connection and close the socket.
- Queue synchronization uses `pthread_mutex_t` + `pthread_cond_t` (`not_empty` / `not_full`).
- HTTP responses send `Connection: close` (no keep-alive).

## Build And Run (Linux)

```bash
gcc -O2 -Wall -Wextra -std=c11 -pthread server.c -o tiny_server
./tiny_server
```

Open in browser:

`http://localhost:8080/`

Notes:

- This code uses POSIX APIs (`pthread`, `arpa/inet.h`, `netinet/in.h`), so it is intended for Linux/Unix-like environments.
- Limits are defined in `server.c`: `MAX_REQUEST_SIZE=16384`, `MAX_RESPONSE_SIZE=32768`.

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

## Thread Pool Q&A

### Diagram: Accept Loop + Worker Queue

```text
                 +-----------------------------------+
                 | Main Thread                       |
                 | accept() new client connection    |
                 +-------------------+---------------+
                                     |
                                     v
                      +------------------------------+
                      | queue_push(client_fd)        |
                      | - lock mutex                 |
                      | - if full: wait(not_full)    |
                      | - write at tail              |
                      | - tail = (tail + 1) % CAP    |
                      | - count++                    |
                      | - signal(not_empty)          |
                      +---------------+--------------+
                                      |
                                      v
                 +-----------------------------------+
                 | Shared Circular Queue             |
                 | fds[], head, tail, count          |
                 +----------------+------------------+
                                  |
          +-----------------------+-----------------------+
          |                       |                       |
          v                       v                       v
 +------------------+   +------------------+   +------------------+
 | Worker Thread 1  |   | Worker Thread 2  |   | Worker Thread N  |
 | queue_pop()      |   | queue_pop()      |   | queue_pop()      |
 | - lock mutex     |   | - lock mutex     |   | - lock mutex     |
 | - if empty:      |   | - if empty:      |   | - if empty:      |
 |   wait(not_empty)|   |   wait(not_empty)|   |   wait(not_empty)|
 | - read at head   |   | - read at head   |   | - read at head   |
 | - head=(head+1)% |   | - count--        |   | - signal(not_full)|
 | - count--        |   | - signal(not_full)|  | - unlock         |
 | - unlock         |   | - unlock         |   | - handle_client()|
 | - handle_client()|   | - handle_client()|   | - close(fd)      |
 | - close(fd)      |   | - close(fd)      |   +------------------+
 +------------------+   +------------------+
```

### 1. I created `THREAD_POOL_SIZE` threads here:

```c
if (pthread_create(&workers[i], NULL, worker_thread_main, NULL) != 0) {
```

How does this work?

Each call to `pthread_create` starts one worker thread, and all workers run `worker_thread_main`.
Inside `worker_thread_main`, each thread loops forever: it pops a `client_fd` from the shared queue, fully handles that request, and then closes the socket.

### 2. What does `queue_pop(ClientQueue *queue)` do?

`queue_pop` safely removes one client socket from the queue:

- It locks the queue mutex.
- If the queue is empty, it waits on `not_empty`.
- When an item exists, it reads `fds[head]`, advances `head` circularly, and decrements `count`.
- It signals `not_full` (because one slot became free), unlocks, and returns the socket fd.

### 3. Is this a way to notify another thread about a specific event?

Yes. `queue->not_empty` and `queue->not_full` are condition variables used for notifications:

- `not_empty`: "there is at least one item in the queue"
- `not_full`: "there is at least one free slot in the queue"

`pthread_cond_signal(&queue->not_empty);` wakes a waiting consumer thread.
`pthread_cond_wait(&queue->not_full, &queue->mutex);` makes a producer wait until space is available (while coordinating with the mutex).

### 4. What does this line mean?

```c
queue->tail = (queue->tail + 1U) % CLIENT_QUEUE_CAPACITY;
```

It advances `tail` by one index in a circular buffer. If `tail` reaches the end, modulo wraps it to zero.

### 5. Can you explain modulo with numbers?

`a % b` is the remainder after dividing `a` by `b`.

Examples:

- `10 % 3 = 1`
- `14 % 5 = 4`
- `20 % 4 = 0`
- `64 % 64 = 0`
- `65 % 64 = 1`

### 6. Use `CLIENT_QUEUE_CAPACITY = 6` as an example.

With capacity `6`, valid indexes are `0..5`.

`next = (current + 1) % 6`

So:

- `0 -> 1`
- `1 -> 2`
- `2 -> 3`
- `3 -> 4`
- `4 -> 5`
- `5 -> 0` (wrap)

