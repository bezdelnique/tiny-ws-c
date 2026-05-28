#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define PORT 8080
#define BACKLOG 128
#define MAX_REQUEST_SIZE 16384
#define MAX_RESPONSE_SIZE 32768
#define MAX_CLIENTS 100

typedef struct {
    char method[8];
    char path[256];
    int content_length;
    const char *body;
    size_t body_len;
} HttpRequest;

typedef struct {
    int fd;
    char read_buf[MAX_REQUEST_SIZE];
    int read_len;
    int header_end;
    int content_length;
    int request_complete;
    int request_parsed;

    char method[8];
    char path[256];
    const char *body_ptr;
    size_t body_len;

    char write_buf[MAX_RESPONSE_SIZE];
    size_t write_len;
    size_t write_sent;
    int should_close;
} Client;

static Client clients[MAX_CLIENTS];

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

static int find_free_slot(void) {
    for (int slot = 0; slot < MAX_CLIENTS; slot++) {
        if (clients[slot].fd < 0) {
            return slot;
        }
    }
    return -1;
}

static void close_client_slot(int slot) {
    if (slot < 0 || slot >= MAX_CLIENTS) {
        return;
    }
    if (clients[slot].fd >= 0) {
        close(clients[slot].fd);
        memset(&clients[slot], 0, sizeof(clients[slot]));
        clients[slot].fd = -1;
    }
}

static int queue_response(Client *c, const char *status, const char *content_type, const char *body) {
    size_t body_len = strlen(body);
    int n = snprintf(
        c->write_buf,
        sizeof(c->write_buf),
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

    if (n < 0 || (size_t)n >= sizeof(c->write_buf)) {
        return -1;
    }

    c->write_len = (size_t)n;
    c->write_sent = 0;
    c->should_close = 1;
    return 0;
}

static void build_get_root_response(Client *c) {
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

    (void)queue_response(c, "200 OK", "text/html; charset=utf-8", html);
}

static void build_post_response(Client *c) {
    if (c->content_length <= 0) {
        (void)queue_response(c, "400 Bad Request", "text/plain; charset=utf-8", "Missing or invalid Content-Length\n");
        return;
    }

    if (c->body_len < (size_t)c->content_length) {
        (void)queue_response(c, "400 Bad Request", "text/plain; charset=utf-8", "Incomplete request body\n");
        return;
    }

    printf("POST /post received (%d bytes):\n", c->content_length);
    fwrite(c->body_ptr, 1, (size_t)c->content_length, stdout);
    printf("\n--- end body ---\n");
    fflush(stdout);

    (void)queue_response(c, "200 OK", "text/plain; charset=utf-8", "Received your POST body. Check server stdout.\n");
}

static void route_request(Client *c) {
    if (strcmp(c->method, "GET") == 0 && strcmp(c->path, "/") == 0) {
        build_get_root_response(c);
        return;
    }

    if (strcmp(c->method, "POST") == 0 && strcmp(c->path, "/post") == 0) {
        build_post_response(c);
        return;
    }

    if (strcmp(c->method, "GET") != 0 && strcmp(c->method, "POST") != 0) {
        (void)queue_response(c, "405 Method Not Allowed", "text/plain; charset=utf-8", "Method not allowed\n");
        return;
    }

    (void)queue_response(c, "404 Not Found", "text/plain; charset=utf-8", "Not found\n");
}

static int add_client(int fd) {
    if (fd < 0) {
        close(fd);
        return -1;
    }
    if (fd >= FD_SETSIZE) {
        close(fd);
        return -1;
    }
    int slot = find_free_slot();
    if (slot < 0) {
        close(fd);
        return -1;
    }

    if (set_nonblocking(fd) < 0) {
        close(fd);
        return -1;
    }

    memset(&clients[slot], 0, sizeof(clients[slot]));
    clients[slot].fd = fd;
    clients[slot].header_end = -1;
    return 0;
}

static void read_client(Client *c) {
    while (c->read_len < MAX_REQUEST_SIZE - 1) {
        ssize_t n = recv(c->fd, c->read_buf + c->read_len, (size_t)(MAX_REQUEST_SIZE - 1 - c->read_len), 0);
        if (n > 0) {
            c->read_len += (int)n;
            c->read_buf[c->read_len] = '\0';

            if (c->header_end < 0) {
                c->header_end = find_header_end(c->read_buf, c->read_len);
                if (c->header_end >= 0) {
                    c->content_length = parse_content_length(c->read_buf);
                    if (c->content_length < 0) {
                        c->request_complete = 1;
                    }
                }
            }

            if (c->header_end >= 0 && c->read_len >= c->header_end + c->content_length) {
                c->request_complete = 1;
                break;
            }
            continue;
        }

        if (n == 0) {
            c->should_close = 1;
            return;
        }

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }

        c->should_close = 1;
        return;
    }

    if (!c->request_complete && c->read_len >= MAX_REQUEST_SIZE - 1) {
        (void)queue_response(c, "413 Payload Too Large", "text/plain; charset=utf-8", "Request too large\n");
        c->request_complete = 1;
        c->request_parsed = 1;
        return;
    }

    if (c->request_complete && !c->request_parsed && c->write_len == 0) {
        HttpRequest req;
        if (parse_request(c->read_buf, c->read_len, &req) < 0) {
            (void)queue_response(c, "400 Bad Request", "text/plain; charset=utf-8", "Bad request\n");
            c->request_parsed = 1;
            return;
        }

        memcpy(c->method, req.method, sizeof(c->method));
        memcpy(c->path, req.path, sizeof(c->path));
        c->content_length = req.content_length;
        c->body_ptr = req.body;
        c->body_len = req.body_len;
        c->request_parsed = 1;

        route_request(c);
    }
}

static void write_client_slot(int slot) {
    Client *c = &clients[slot];
    while (c->write_sent < c->write_len) {
        ssize_t n = send(c->fd, c->write_buf + c->write_sent, c->write_len - c->write_sent, 0);
        if (n > 0) {
            c->write_sent += (size_t)n;
            continue;
        }

        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }

        c->should_close = 1;
        return;
    }

    if (c->write_sent >= c->write_len && c->should_close) {
        close_client_slot(slot);
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
    }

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
        perror("fcntl");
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

    printf("Tiny C HTTP server listening on http://0.0.0.0:%d\n", PORT);

    while (1) {
        fd_set readfds;
        fd_set writefds;
        FD_ZERO(&readfds);
        FD_ZERO(&writefds);

        FD_SET(server_fd, &readfds);
        int maxfd = server_fd;

        for (int slot = 0; slot < MAX_CLIENTS; slot++) {
            if (clients[slot].fd < 0) {
                continue;
            }
            int fd = clients[slot].fd;

            if (!clients[slot].request_complete && clients[slot].write_len == 0) {
                FD_SET(fd, &readfds);
            }

            if (clients[slot].write_len > clients[slot].write_sent) {
                FD_SET(fd, &writefds);
            }

            if (fd > maxfd) {
                maxfd = fd;
            }
        }

        int ready = select(maxfd + 1, &readfds, &writefds, NULL, NULL);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            break;
        }

        if (FD_ISSET(server_fd, &readfds)) {
            while (1) {
                struct sockaddr_in client_addr;
                socklen_t client_len = sizeof(client_addr);
                int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
                if (client_fd < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == EINTR) {
                        continue;
                    }
                    perror("accept");
                    break;
                }

                (void)add_client(client_fd);
            }
        }

        for (int slot = 0; slot < MAX_CLIENTS; slot++) {
            if (clients[slot].fd < 0) {
                continue;
            }
            int fd = clients[slot].fd;

            if (FD_ISSET(fd, &readfds)) {
                read_client(&clients[slot]);
            }

            if (clients[slot].fd < 0) {
                continue;
            }
            fd = clients[slot].fd;

            if (FD_ISSET(fd, &writefds)) {
                write_client_slot(slot);
            }

            if (clients[slot].fd >= 0 && clients[slot].should_close && clients[slot].write_len == 0) {
                close_client_slot(slot);
            }
        }
    }

    for (int slot = 0; slot < MAX_CLIENTS; slot++) {
        if (clients[slot].fd >= 0) {
            close_client_slot(slot);
        }
    }

    close(server_fd);
    return 0;
}
