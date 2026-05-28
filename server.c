#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define PORT 8080
#define BACKLOG 16
#define THREAD_POOL_SIZE 8
#define CLIENT_QUEUE_CAPACITY 64
#define MAX_REQUEST_SIZE 16384
#define MAX_RESPONSE_SIZE 32768

typedef struct {
    char method[8];
    char path[256];
    int content_length;
    const char *body;
    size_t body_len;
} HttpRequest;

typedef struct {
    int fds[CLIENT_QUEUE_CAPACITY];
    size_t head;
    size_t tail;
    size_t count;
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
} ClientQueue;

static ClientQueue g_client_queue = {
    .head = 0,
    .tail = 0,
    .count = 0,
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .not_empty = PTHREAD_COND_INITIALIZER,
    .not_full = PTHREAD_COND_INITIALIZER
};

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

static int send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n <= 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static void send_response(int client_fd, const char *status, const char *content_type, const char *body) {
    char response[MAX_RESPONSE_SIZE];
    size_t body_len = strlen(body);

    int n = snprintf(
        response,
        sizeof(response),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        status,
        content_type,
        body_len,
        body
    );

    if (n < 0) {
        return;
    }

    if ((size_t)n > sizeof(response)) {
        return;
    }

    send_all(client_fd, response, (size_t)n);
}

static void handle_get_root(int client_fd) {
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

    send_response(client_fd, "200 OK", "text/html; charset=utf-8", html);
}

static void handle_post(int client_fd, const HttpRequest *req) {
    if (req->content_length <= 0) {
        send_response(client_fd, "400 Bad Request", "text/plain; charset=utf-8", "Missing or invalid Content-Length\n");
        return;
    }

    if (req->body_len < (size_t)req->content_length) {
        send_response(client_fd, "400 Bad Request", "text/plain; charset=utf-8", "Incomplete request body\n");
        return;
    }

    printf("POST /post received (%d bytes):\n", req->content_length);
    fwrite(req->body, 1, (size_t)req->content_length, stdout);
    printf("\n--- end body ---\n");
    fflush(stdout);

    send_response(client_fd, "200 OK", "text/plain; charset=utf-8", "Received your POST body. Check server stdout.\n");
}

static void handle_client(int client_fd) {
    char buffer[MAX_REQUEST_SIZE];
    memset(buffer, 0, sizeof(buffer));

    int received = 0;
    while (received < (int)sizeof(buffer) - 1) {
        ssize_t n = recv(client_fd, buffer + received, sizeof(buffer) - 1 - (size_t)received, 0);
        if (n < 0) {
            return;
        }
        if (n == 0) {
            break;
        }
        received += (int)n;

        int header_end = find_header_end(buffer, received);
        if (header_end >= 0) {
            int content_length = parse_content_length(buffer);
            if (content_length < 0) {
                break;
            }
            if (received >= header_end + content_length) {
                break;
            }
        }
    }

    HttpRequest req;
    if (parse_request(buffer, received, &req) < 0) {
        send_response(client_fd, "400 Bad Request", "text/plain; charset=utf-8", "Bad request\n");
        return;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/") == 0) {
        handle_get_root(client_fd);
        return;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/post") == 0) {
        handle_post(client_fd, &req);
        return;
    }

    if (strcmp(req.method, "GET") != 0 && strcmp(req.method, "POST") != 0) {
        send_response(client_fd, "405 Method Not Allowed", "text/plain; charset=utf-8", "Method not allowed\n");
        return;
    }

    send_response(client_fd, "404 Not Found", "text/plain; charset=utf-8", "Not found\n");
}

static void queue_push(ClientQueue *queue, int client_fd) {
    pthread_mutex_lock(&queue->mutex);
    while (queue->count == CLIENT_QUEUE_CAPACITY) {
        pthread_cond_wait(&queue->not_full, &queue->mutex);
    }

    queue->fds[queue->tail] = client_fd;
    queue->tail = (queue->tail + 1U) % CLIENT_QUEUE_CAPACITY;
    queue->count++;

    pthread_cond_signal(&queue->not_empty);
    pthread_mutex_unlock(&queue->mutex);
}

static int queue_pop(ClientQueue *queue) {
    int client_fd;

    pthread_mutex_lock(&queue->mutex);
    while (queue->count == 0) {
        pthread_cond_wait(&queue->not_empty, &queue->mutex);
    }

    client_fd = queue->fds[queue->head];
    queue->head = (queue->head + 1U) % CLIENT_QUEUE_CAPACITY;
    queue->count--;

    pthread_cond_signal(&queue->not_full);
    pthread_mutex_unlock(&queue->mutex);
    return client_fd;
}

static void *worker_thread_main(void *arg) {
    (void)arg;
    for (;;) {
        int client_fd = queue_pop(&g_client_queue);
        handle_client(client_fd);
        close(client_fd);
    }

    return NULL;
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

    pthread_t workers[THREAD_POOL_SIZE];
    for (size_t i = 0; i < THREAD_POOL_SIZE; i++) {
        /* Uses POSIX pthreads (lightweight threads vs process-per-connection), which is not universally portable. */
        if (pthread_create(&workers[i], NULL, worker_thread_main, NULL) != 0) {
            perror("pthread_create");
            close(server_fd);
            return 1;
        }
        if (pthread_detach(workers[i]) != 0) {
            perror("pthread_detach");
            close(server_fd);
            return 1;
        }
    }

    printf("Tiny C HTTP server listening on http://0.0.0.0:%d\n", PORT);

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            break;
        }
        queue_push(&g_client_queue, client_fd);
    }

    close(server_fd);
    return 0;
}
