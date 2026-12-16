#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>
#define MAX_HEADER_SIZE 16384
#define MAX_PATH_LEN    4096

#define REQ_BUF_SIZE   8192
#define MAX_PATH_LEN   4096
#define RECV_TIMEOUT_S 5

static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_child_exited = 0;

static void on_sigchld(int sig) {
    (void)sig;
    g_child_exited = 1;
}
static char g_root[PATH_MAX];

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static const char *mime_type(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (!strcasecmp(dot, ".html") || !strcasecmp(dot, ".htm")) return "text/html; charset=utf-8";
    if (!strcasecmp(dot, ".css"))  return "text/css; charset=utf-8";
    if (!strcasecmp(dot, ".js"))   return "application/javascript; charset=utf-8";
    if (!strcasecmp(dot, ".txt"))  return "text/plain; charset=utf-8";
    if (!strcasecmp(dot, ".png"))  return "image/png";
    if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) return "image/jpeg";
    if (!strcasecmp(dot, ".gif"))  return "image/gif";
    return "application/octet-stream";
}

static int send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void send_error(int fd, int code, const char *reason, const char *msg) {
    char body[512];
    int blen = snprintf(body, sizeof(body),
        "<!doctype html><html><head><title>%d %s</title></head>"
        "<body><h1>%d %s</h1><p>%s</p></body></html>\n",
        code, reason, code, reason, msg);

    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n",
        code, reason, blen);

    send_all(fd, hdr, (size_t)hlen);
    send_all(fd, body, (size_t)blen);
}

static int url_decode(char *s) {
    char *dst = s;
    for (char *src = s; *src; ++src) {
        if (*src == '%') {
            if (!src[1] || !src[2]) return -1;
            char hex[3] = { src[1], src[2], 0 };
            char *end = NULL;
            long v = strtol(hex, &end, 16);
            if (end != hex + 2) return -1;
            *dst++ = (char)v;
            src += 2;
        } else {
            *dst++ = *src;
        }
    }
    *dst = '\0';
    return 0;
}



static void handle_client(int cfd) {
    struct timeval tv = { .tv_sec = RECV_TIMEOUT_S, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[REQ_BUF_SIZE];
    size_t total = 0;
    int headers_done = 0;
    while (total < MAX_HEADER_SIZE && !headers_done) {
        ssize_t n = recv(cfd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (n == 0) break;
        total += (size_t)n;
        buf[total] = '\0';
        if (strstr(buf, "\r\n\r\n") != NULL) {
            headers_done = 1;
        }
    }

    if (total == 0) return;

    if (!headers_done) {
        send_error(cfd, 413, "Payload too large",
                   "Request headers too large");
        return;
    }

    char *line_end = strstr(buf, "\r\n");
    if (!line_end) { send_error(cfd, 400, "Bad Request", "Malformed request"); return; }
    *line_end = '\0';

    char method[16], target[MAX_PATH_LEN], version[16];
    if (sscanf(buf, "%15s %4095s %15s", method, target, version) != 3) {
        send_error(cfd, 400, "Bad Request", "Malformed request line");
        return;
    }

    if (strcmp(method, "GET") != 0) {
        send_error(cfd, 405, "Method Not Allowed", "Only GET is supported");
        return;
    }

    char *q = strchr(target, '?');
    if (q) *q = '\0';

    if (url_decode(target) != 0) {
        send_error(cfd, 400, "Bad Request", "Bad URL encoding");
        return;
    }

    if (strstr(target, "..")) {
        send_error(cfd, 403, "Forbidden", "Path traversal denied");
        return;
    }
    char full[MAX_PATH_LEN+16];
    if (strcmp(target, "/") == 0) {
        snprintf(full, sizeof(full), "%s/index.html", g_root);
    } else {
        snprintf(full, sizeof(full), "%s%s", g_root, target);
    }

    char resolved[PATH_MAX];
    if (!realpath(full, resolved)) {
        send_error(cfd, 404, "Not Found", "File not found");
        return;
    }
    size_t root_len = strlen(g_root);
    if (strncmp(resolved, g_root, root_len) != 0 ||
        (resolved[root_len] != '\0' && resolved[root_len] != '/')) {
        send_error(cfd, 403, "Forbidden", "Outside root");
        return;
    }

    struct stat st;
    if (stat(resolved, &st) != 0) {
        send_error(cfd, 404, "Not Found", "File not found");
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        send_error(cfd, 403, "Forbidden", "Directory listing disabled");
        return;
    }
    if (!(st.st_mode & S_IROTH) && access(resolved, R_OK) != 0) {
        send_error(cfd, 403, "Forbidden", "No read permission");
        return;
    }

    int ffd = open(resolved, O_RDONLY);
    if (ffd < 0) {
        send_error(cfd, 403, "Forbidden", "Cannot open file");
        return;
    }

    const char *mime = mime_type(resolved);
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %lld\r\n"
        "Connection: close\r\n"
        "\r\n",
        mime, (long long)st.st_size);

    if (send_all(cfd, hdr, (size_t)hlen) != 0) { close(ffd); return; }

    off_t offset = 0;
    off_t remaining = st.st_size;
    while (remaining > 0) {
        ssize_t sent = sendfile(cfd, ffd, &offset, (size_t)remaining);
        if (sent < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (sent == 0) break;
        remaining -= sent;
    }

    close(ffd);
}

int main(int argc, char **argv) {
    int port = 8080;
    const char *root_arg = "./www";
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root_arg = argv[++i];
        } else {
            fprintf(stderr, "Usage: %s [--port N] [--root DIR]\n", argv[0]);
            return 1;
        }
    }
    if (port < 1 || port > 65535) {
        fprintf(stderr, "Invalid port\n");
        return 1;
    }

    if (!realpath(root_arg, g_root)) {
        fprintf(stderr, "Root dir '%s' not found: %s\n", root_arg, strerror(errno));
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct sigaction sa_chld = {0};
    sa_chld.sa_handler = on_sigchld;
    sa_chld.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa_chld, NULL);

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) { perror("socket"); return 1; }

    int yes = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); close(sfd); return 1;
    }
    if (listen(sfd, SOMAXCONN) < 0) {
        perror("listen"); close(sfd); return 1;
    }

    fprintf(stderr, "Serving %s on http://0.0.0.0:%d\n", g_root, port);

    while (g_running) {
        if (g_child_exited) {
            g_child_exited = 0;
            while (waitpid(-1, NULL, WNOHANG) > 0) {
            }
        }
        struct sockaddr_in cli;
        socklen_t clilen = sizeof(cli);
        int cfd = accept(sfd, (struct sockaddr *)&cli, &clilen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(sfd);
            handle_client(cfd);
            close(cfd);
            _exit(0);
        } else if (pid > 0) {
            close(cfd);
        } else {
            perror("fork");
            close(cfd);
        }
    }

    close(sfd);
    return 0;
}