#define _XOPEN_SOURCE 700

#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int open_listener(const char *port)
{
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
        .ai_flags = AI_NUMERICSERV
    };
    struct addrinfo *address;
    if (getaddrinfo("127.0.0.1", port, &hints, &address) != 0)
        return -1;

    int fd = socket(address->ai_family, address->ai_socktype,
                    address->ai_protocol);
    if (fd >= 0) {
        int reuse = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0 ||
            bind(fd, address->ai_addr, address->ai_addrlen) < 0 ||
            listen(fd, 128) < 0) {
            close(fd);
            fd = -1;
        }
    }

    freeaddrinfo(address);
    return fd;
}

static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n <= 0)
            return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static const char *content_type(const char *path)
{
    const char *ext = strrchr(path, '.');
    if (ext == NULL)
        return "application/octet-stream";
    if (strcmp(ext, ".html") == 0 || strcmp(ext, ".htm") == 0)
        return "text/html";
    if (strcmp(ext, ".txt") == 0)
        return "text/plain";
    if (strcmp(ext, ".css") == 0)
        return "text/css";
    if (strcmp(ext, ".js") == 0)
        return "text/javascript";
    if (strcmp(ext, ".png") == 0)
        return "image/png";
    if (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0)
        return "image/jpeg";
    return "application/octet-stream";
}

static int send_headers(int fd, const char *status, const char *type,
                        intmax_t length)
{
    char header[256];
    int n = snprintf(header, sizeof header,
                     "HTTP/1.0 %s\r\n"
                     "Content-Length: %jd\r\n"
                     "Content-Type: %s\r\n"
                     "Connection: close\r\n\r\n",
                     status, length, type);
    if (n < 0 || (size_t)n >= sizeof header)
        return -1;
    return write_all(fd, header, (size_t)n);
}

static int open_resource(const char *root, const char *target)
{
    char path[PATH_MAX];
    int n = snprintf(path, sizeof path, "%s%s", root, target);
    if (n < 0 || (size_t)n >= sizeof path)
        return -1;

    char resolved[PATH_MAX];
    if (realpath(path, resolved) == NULL)
        return -1;

    size_t root_len = strlen(root);
    if (strcmp(root, "/") != 0 &&
        (strncmp(resolved, root, root_len) != 0 || resolved[root_len] != '/'))
        return -1;

    return open(resolved, O_RDONLY | O_NONBLOCK);
}

static void log_access(int logfd, const char *client_ip, const char *request,
                       int status, intmax_t bytes)
{
    time_t now = time(NULL);
    struct tm local;
    char timestamp[64] = "-";
    if (localtime_r(&now, &local) != NULL)
        strftime(timestamp, sizeof timestamp, "%d/%b/%Y:%H:%M:%S %z", &local);

    char line[1400];
    int len = snprintf(line, sizeof line, "%s - - [%s] \"%s\" %d %jd\n",
                       client_ip, timestamp, request, status, bytes);
    /* Append each complete record with one write across forked children. */
    if (len > 0 && (size_t)len < sizeof line)
        write(logfd, line, (size_t)len);
}

static void handle_client(int connfd, const char *root, int logfd,
                          const char *client_ip)
{
    char buf[8192];
    size_t used = 0;
    char *line_end = NULL;

    /* TCP can split one request across several reads. */
    while (used < sizeof buf - 1) {
        ssize_t n = read(connfd, buf + used, sizeof buf - 1 - used);
        if (n <= 0)
            return;
        used += (size_t)n;
        buf[used] = '\0';
        if (strstr(buf, "\r\n\r\n") != NULL ||
            strstr(buf, "\n\n") != NULL) {
            line_end = strchr(buf, '\n');
            break;
        }
    }

    char method[16], target[1024], version[16], extra;
    if (line_end != NULL)
        *line_end = '\0';
    if (line_end == NULL ||
        sscanf(buf, "%15s %1023s %15s %c", method, target, version, &extra) != 3 ||
        target[0] != '/' ||
        (strcmp(version, "HTTP/1.0") != 0 && strcmp(version, "HTTP/1.1") != 0) ||
        strcmp(method, "GET") != 0)
        return;

    char request[sizeof method + sizeof target + sizeof version];
    snprintf(request, sizeof request, "%s %s %s", method, target, version);
    for (char *p = request; *p != '\0'; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c == 127 || c == '"' || c == '\\')
            *p = '?';
    }

    char *query = strchr(target, '?');
    if (query != NULL)
        *query = '\0';
    if (target[1] == '\0')
        strcpy(target, "/index.html");

    const char *type = content_type(target);
    int filefd = open_resource(root, target);
    struct stat info;
    struct stat log_info;
    if (filefd < 0 || fstat(filefd, &info) < 0 || !S_ISREG(info.st_mode) ||
        fstat(logfd, &log_info) < 0 ||
        (info.st_dev == log_info.st_dev && info.st_ino == log_info.st_ino)) {
        if (filefd >= 0)
            close(filefd);
        send_headers(connfd, "404 Not Found", "text/plain", 0);
        log_access(logfd, client_ip, request, 404, 0);
        return;
    }

    intmax_t bytes = 0;
    if (send_headers(connfd, "200 OK", type, (intmax_t)info.st_size) == 0) {
        off_t remaining = info.st_size;
        while (remaining > 0) {
            size_t chunk = sizeof buf;
            if (remaining < (off_t)chunk)
                chunk = (size_t)remaining;
            ssize_t n = read(filefd, buf, chunk);
            if (n <= 0 || write_all(connfd, buf, (size_t)n) < 0)
                break;
            remaining -= n;
            bytes += n;
        }
    }

    close(filefd);
    log_access(logfd, client_ip, request, 200, bytes);
}

int main(int argc, char *argv[])
{
    if (argc > 3) return 1;
    const char *port = argc >= 2 ? argv[1] : "8080";
    const char *root = argc == 3 ? argv[2] : ".";

    /* Explicitly ignore SIGCHLD so exited children are reaped automatically. */
    struct sigaction ignore = { .sa_handler = SIG_IGN };
    sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGCHLD, &ignore, NULL) < 0 || sigaction(SIGPIPE, &ignore, NULL) < 0) return 1;

    char document_root[PATH_MAX];
    struct stat root_info;
    if (realpath(root, document_root) == NULL ||
        stat(document_root, &root_info) < 0 || !S_ISDIR(root_info.st_mode))
        return 1;
    int listenfd = open_listener(port);
    if (listenfd < 0) return 1;

    int logfd = open("access.log", O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
    if (logfd < 0) {
        close(listenfd);
        return 1;
    }

    fprintf(stderr, "Listening on 127.0.0.1:%s\n", port);
    while (1) {
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof peer;
        int connfd = accept(listenfd, (struct sockaddr *)&peer, &peer_len);
        if (connfd < 0)
            break;
        if (fork() == 0) {
            close(listenfd);
            char client_ip[64];
            if (getnameinfo((struct sockaddr *)&peer, peer_len,
                            client_ip, sizeof client_ip, NULL, 0, NI_NUMERICHOST) != 0)
                strcpy(client_ip, "-");
            handle_client(connfd, document_root, logfd, client_ip);
            close(logfd);
            close(connfd);
            _exit(0);
        }

        close(connfd);
    }

    close(logfd);
    close(listenfd);
    return 1;
}
