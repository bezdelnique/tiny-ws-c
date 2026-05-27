#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#define PORT 8080
#define BACKLOG 128
#define MAX_EVENTS 128
#define MAX_TASKS 2048
#define MAX_REQUEST_SIZE 16384
#define MAX_RESPONSE_SIZE 32768

typedef enum {
    TASK_UNUSED = 0,
    TASK_RUNNABLE,
    TASK_WAIT_READ,
    TASK_WAIT_WRITE,
    TASK_DONE
} TaskStatus;

typedef enum {
    CONN_READ_REQUEST = 0,
    CONN_WRITE_RESPONSE,
    CONN_DONE
} ConnState;

typedef struct {
    char method[8];
    char path[256];
    int content_length;
    const char *body;
    size_t body_len;
} HttpRequest;

typedef struct Task Task;

typedef struct {
    int fd;
    ConnState state;

    char request_buf[MAX_REQUEST_SIZE];
    size_t request_len;

    char response_buf[MAX_RESPONSE_SIZE];
    size_t response_len;
    size_t response_sent;
} ConnectionCtx;

struct Task {
    int id;
    TaskStatus status;
    int wait_fd;
    ConnectionCtx conn;
};

typedef struct {
    int epoll_fd;
    int listener_fd;

    Task tasks[MAX_TASKS];
    int runnable_queue[MAX_TASKS];
    int q_head;
    int q_tail;
    int active_tasks;
} Scheduler;

static int find_header_end(const char *buf, int len) {
    for (int i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return i + 4;
        }
    }
    return -1;
}

static int parse_content_length(const char *headers) {
    const char *p = headers;
    while ((p = strstr(p, "\r\n")) != NULL) {
        p += 2;
        if (strncasecmp(p, "Content-Length:", 15) == 0) {
            p += 15;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            return atoi(p);
        }
    }
    return 0;
}

static int parse_request(char *buf, int len, HttpRequest *req) {
    memset(req, 0, sizeof(*req));

    int header_end = find_header_end(buf, len);
    if (header_end < 0) {
        return -1;
    }

    char *line_end = strstr(buf, "\r\n");
    if (!line_end) {
        return -1;
    }

    *line_end = '\0';
    if (sscanf(buf, "%7s %255s", req->method, req->path) != 2) {
        return -1;
    }
    *line_end = '\r';

    req->content_length = parse_content_length(buf);
    if (req->content_length < 0) {
        return -1;
    }

    req->body = buf + header_end;
    req->body_len = (size_t)(len - header_end);

    return header_end;
}

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }
    return 0;
}

static int epoll_add_fd(int epoll_fd, int fd, uint32_t events, int data_fd) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.fd = data_fd;
    return epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev);
}

static int epoll_mod_fd(int epoll_fd, int fd, uint32_t events, int data_fd) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.fd = data_fd;
    return epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fd, &ev);
}

static void enqueue_runnable(Scheduler *sched, int task_id) {
    int next_tail = (sched->q_tail + 1) % MAX_TASKS;
    if (next_tail == sched->q_head) {
        return;
    }
    sched->runnable_queue[sched->q_tail] = task_id;
    sched->q_tail = next_tail;
}

static int dequeue_runnable(Scheduler *sched) {
    if (sched->q_head == sched->q_tail) {
        return -1;
    }
    int task_id = sched->runnable_queue[sched->q_head];
    sched->q_head = (sched->q_head + 1) % MAX_TASKS;
    return task_id;
}

static Task *task_create(Scheduler *sched, int fd) {
    for (int i = 0; i < MAX_TASKS; i++) {
        if (sched->tasks[i].status == TASK_UNUSED || sched->tasks[i].status == TASK_DONE) {
            Task *task = &sched->tasks[i];
            memset(task, 0, sizeof(*task));
            task->id = i;
            task->status = TASK_RUNNABLE;
            task->wait_fd = -1;
            task->conn.fd = fd;
            task->conn.state = CONN_READ_REQUEST;
            sched->active_tasks++;
            enqueue_runnable(sched, i);
            return task;
        }
    }
    return NULL;
}

static void task_yield(Task *task) {
    task->status = TASK_RUNNABLE;
}

static void task_wait_readable(Scheduler *sched, Task *task, int fd) {
    task->status = TASK_WAIT_READ;
    task->wait_fd = fd;
    if (epoll_mod_fd(sched->epoll_fd, fd, EPOLLIN | EPOLLET | EPOLLRDHUP, fd) < 0) {
        task->status = TASK_DONE;
    }
}

static void task_wait_writable(Scheduler *sched, Task *task, int fd) {
    task->status = TASK_WAIT_WRITE;
    task->wait_fd = fd;
    if (epoll_mod_fd(sched->epoll_fd, fd, EPOLLOUT | EPOLLET | EPOLLRDHUP, fd) < 0) {
        task->status = TASK_DONE;
    }
}

static void task_finish(Scheduler *sched, Task *task) {
    if (task->conn.fd >= 0) {
        epoll_ctl(sched->epoll_fd, EPOLL_CTL_DEL, task->conn.fd, NULL);
        close(task->conn.fd);
        task->conn.fd = -1;
    }
    if (task->status != TASK_DONE) {
        sched->active_tasks--;
    }
    task->status = TASK_DONE;
}

static ssize_t gt_recv(Scheduler *sched, Task *task, void *buf, size_t len) {
    for (;;) {
        ssize_t n = recv(task->conn.fd, buf, len, 0);
        if (n >= 0) {
            return n;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            task_wait_readable(sched, task, task->conn.fd);
            return -2;
        }
        return -1;
    }
}

static int gt_send_all(Scheduler *sched, Task *task, const char *buf, size_t len, size_t *offset) {
    while (*offset < len) {
        ssize_t n = send(task->conn.fd, buf + *offset, len - *offset, 0);
        if (n > 0) {
            *offset += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            task_wait_writable(sched, task, task->conn.fd);
            return 0;
        }
        return -1;
    }
    return 1;
}

static int build_response(char *out, size_t out_size, const char *status, const char *content_type, const char *body) {
    size_t body_len = strlen(body);
    int n = snprintf(
        out,
        out_size,
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        status,
        content_type,
        body_len,
        body);

    if (n < 0 || (size_t)n >= out_size) {
        return -1;
    }
    return n;
}

static int route_request(ConnectionCtx *conn) {
    HttpRequest req;
    if (parse_request(conn->request_buf, (int)conn->request_len, &req) < 0) {
        return build_response(conn->response_buf, sizeof(conn->response_buf), "400 Bad Request", "text/plain; charset=utf-8", "Bad request\n");
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/") == 0) {
        const char *html =
            "<!doctype html>"
            "<html><head><meta charset='utf-8'><title>Tiny C Server</title></head>"
            "<body>"
            "<h1>Tiny C Web Server</h1>"
            "<form method='POST' action='/post'>"
            "<textarea name='text' rows='8' cols='60'>Sample data from textarea</textarea><br>"
            "<button type='submit'>Send</button>"
            "</form>"
            "</body></html>";
        return build_response(conn->response_buf, sizeof(conn->response_buf), "200 OK", "text/html; charset=utf-8", html);
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/post") == 0) {
        if (req.content_length <= 0) {
            return build_response(conn->response_buf, sizeof(conn->response_buf), "400 Bad Request", "text/plain; charset=utf-8", "Missing or invalid Content-Length\n");
        }

        if (req.body_len < (size_t)req.content_length) {
            return build_response(conn->response_buf, sizeof(conn->response_buf), "400 Bad Request", "text/plain; charset=utf-8", "Incomplete request body\n");
        }

        printf("POST /post received (%d bytes):\n", req.content_length);
        fwrite(req.body, 1, (size_t)req.content_length, stdout);
        printf("\n--- end body ---\n");
        fflush(stdout);

        return build_response(conn->response_buf, sizeof(conn->response_buf), "200 OK", "text/plain; charset=utf-8", "Received your POST body. Check server stdout.\n");
    }

    if (strcmp(req.method, "GET") != 0 && strcmp(req.method, "POST") != 0) {
        return build_response(conn->response_buf, sizeof(conn->response_buf), "405 Method Not Allowed", "text/plain; charset=utf-8", "Method not allowed\n");
    }

    return build_response(conn->response_buf, sizeof(conn->response_buf), "404 Not Found", "text/plain; charset=utf-8", "Not found\n");
}

static void run_connection_task(Scheduler *sched, Task *task) {
    ConnectionCtx *conn = &task->conn;

    if (conn->state == CONN_READ_REQUEST) {
        for (;;) {
            if (conn->request_len >= sizeof(conn->request_buf) - 1) {
                conn->response_len = (size_t)build_response(conn->response_buf, sizeof(conn->response_buf), "400 Bad Request", "text/plain; charset=utf-8", "Bad request\n");
                conn->response_sent = 0;
                conn->state = CONN_WRITE_RESPONSE;
                break;
            }

            ssize_t n = gt_recv(sched, task, conn->request_buf + conn->request_len, sizeof(conn->request_buf) - 1 - conn->request_len);
            if (n == -2) {
                return;
            }
            if (n < 0) {
                task_finish(sched, task);
                return;
            }
            if (n == 0) {
                if (conn->request_len == 0) {
                    task_finish(sched, task);
                    return;
                }
                break;
            }

            conn->request_len += (size_t)n;
            conn->request_buf[conn->request_len] = '\0';

            int header_end = find_header_end(conn->request_buf, (int)conn->request_len);
            if (header_end >= 0) {
                int content_length = parse_content_length(conn->request_buf);
                if (content_length < 0) {
                    conn->response_len = (size_t)build_response(conn->response_buf, sizeof(conn->response_buf), "400 Bad Request", "text/plain; charset=utf-8", "Bad request\n");
                    conn->response_sent = 0;
                    conn->state = CONN_WRITE_RESPONSE;
                    break;
                }
                if ((int)conn->request_len >= header_end + content_length) {
                    break;
                }
            }
        }

        if (conn->state == CONN_READ_REQUEST) {
            int n = route_request(conn);
            if (n < 0) {
                task_finish(sched, task);
                return;
            }
            conn->response_len = (size_t)n;
            conn->response_sent = 0;
            conn->state = CONN_WRITE_RESPONSE;
        }
    }

    if (conn->state == CONN_WRITE_RESPONSE) {
        int rc = gt_send_all(sched, task, conn->response_buf, conn->response_len, &conn->response_sent);
        if (rc == 0) {
            return;
        }
        if (rc < 0) {
            task_finish(sched, task);
            return;
        }
        conn->state = CONN_DONE;
    }

    if (conn->state == CONN_DONE) {
        task_finish(sched, task);
    }
}

static void accept_new_connections(Scheduler *sched) {
    for (;;) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(sched->listener_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            return;
        }

        if (set_nonblocking(client_fd) < 0) {
            close(client_fd);
            continue;
        }

        if (epoll_add_fd(sched->epoll_fd, client_fd, EPOLLIN | EPOLLET | EPOLLRDHUP, client_fd) < 0) {
            close(client_fd);
            continue;
        }

        Task *task = task_create(sched, client_fd);
        if (!task) {
            epoll_ctl(sched->epoll_fd, EPOLL_CTL_DEL, client_fd, NULL);
            close(client_fd);
        }
    }
}

static Task *find_task_by_fd(Scheduler *sched, int fd) {
    for (int i = 0; i < MAX_TASKS; i++) {
        Task *task = &sched->tasks[i];
        if (task->status != TASK_UNUSED && task->status != TASK_DONE && task->conn.fd == fd) {
            return task;
        }
    }
    return NULL;
}

static int scheduler_init(Scheduler *sched, int listener_fd) {
    memset(sched, 0, sizeof(*sched));
    sched->listener_fd = listener_fd;
    for (int i = 0; i < MAX_TASKS; i++) {
        sched->tasks[i].status = TASK_UNUSED;
        sched->tasks[i].conn.fd = -1;
        sched->tasks[i].wait_fd = -1;
    }

    sched->epoll_fd = epoll_create1(0);
    if (sched->epoll_fd < 0) {
        return -1;
    }

    if (epoll_add_fd(sched->epoll_fd, listener_fd, EPOLLIN, listener_fd) < 0) {
        close(sched->epoll_fd);
        return -1;
    }

    return 0;
}

static void scheduler_run(Scheduler *sched) {
    struct epoll_event events[MAX_EVENTS];

    while (1) {
        int task_id;
        while ((task_id = dequeue_runnable(sched)) >= 0) {
            Task *task = &sched->tasks[task_id];
            if (task->status == TASK_DONE || task->status == TASK_UNUSED) {
                continue;
            }

            task->status = TASK_RUNNABLE;
            run_connection_task(sched, task);

            if (task->status == TASK_RUNNABLE) {
                task_yield(task);
                enqueue_runnable(sched, task->id);
            }
        }

        int n = epoll_wait(sched->epoll_fd, events, MAX_EVENTS, -1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            uint32_t ev = events[i].events;

            if (fd == sched->listener_fd) {
                accept_new_connections(sched);
                continue;
            }

            Task *task = find_task_by_fd(sched, fd);
            if (!task) {
                continue;
            }

            if (ev & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
                task_finish(sched, task);
                continue;
            }

            if (task->status == TASK_WAIT_READ && (ev & EPOLLIN)) {
                task->status = TASK_RUNNABLE;
                enqueue_runnable(sched, task->id);
            } else if (task->status == TASK_WAIT_WRITE && (ev & EPOLLOUT)) {
                task->status = TASK_RUNNABLE;
                enqueue_runnable(sched, task->id);
            }
        }
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt");
        close(server_fd);
        return 1;
    }

    if (set_nonblocking(server_fd) < 0) {
        perror("fcntl(O_NONBLOCK)");
        close(server_fd);
        return 1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PORT);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, BACKLOG) < 0) {
        perror("listen");
        close(server_fd);
        return 1;
    }

    Scheduler *sched = (Scheduler *)calloc(1, sizeof(Scheduler));
    if (!sched) {
        perror("calloc");
        close(server_fd);
        return 1;
    }

    if (scheduler_init(sched, server_fd) < 0) {
        perror("scheduler_init");
        free(sched);
        close(server_fd);
        return 1;
    }

    printf("Tiny C HTTP server (green-thread scheduler) listening on http://0.0.0.0:%d\n", PORT);

    scheduler_run(sched);

    close(sched->epoll_fd);
    free(sched);
    close(server_fd);
    return 0;
}
