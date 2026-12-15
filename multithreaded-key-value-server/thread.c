#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define HASH_NONFATAL_OOM 1
#include "uthash.h"

#define WORKER_COUNT 8
#define MAX_TASKS 16
#define MAX_HEADERS 16384
#define MAX_VALUE (1024 * 1024)
#define IO_TIMEOUT 5

static int queue[MAX_TASKS];
static size_t head, tail, task_count;
static int stopping;
static volatile sig_atomic_t stop_requested;

static pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_not_empty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t queue_not_full = PTHREAD_COND_INITIALIZER;

typedef struct {
    char *key;
    char *value;
    UT_hash_handle hh;
} Entry;

static Entry *table;
static pthread_mutex_t table_mutex = PTHREAD_MUTEX_INITIALIZER;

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

static int send_response(int fd, const char *status, const char *body)
{
    char header[256];
    size_t length = body ? strlen(body) : 0;
    int n;

    if (strcmp(status, "204 No Content") == 0) {
        length = 0;
        n = snprintf(header, sizeof header,
                     "HTTP/1.0 %s\r\nConnection: close\r\n\r\n", status);
    } else {
        n = snprintf(header, sizeof header,
                     "HTTP/1.0 %s\r\nContent-Length: %zu\r\n"
                     "Content-Type: text/plain\r\nConnection: close\r\n%s\r\n",
                     status, length, strcmp(status, "405 Method Not Allowed") == 0
                         ? "Allow: GET, PUT, DELETE\r\n" : "");
    }
    if (n < 0 || (size_t)n >= sizeof header)
        return -1;

    const char *parts[] = {header, body};
    const size_t sizes[] = {(size_t)n, length};
    for (size_t i = 0; i < 2; i++) {
        size_t sent = 0;
        while (sent < sizes[i]) {
            ssize_t count = write(fd, parts[i] + sent, sizes[i] - sent);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                return -1;
            sent += (size_t)count;
        }
    }
    return 0;
}

static void free_entry(Entry *entry)
{
    free(entry->key);
    free(entry->value);
    free(entry);
}

static const char *read_headers(FILE *input, size_t *length, int *has_length)
{
    char line[4096];
    size_t total = 0;

    while (fgets(line, sizeof line, input) != NULL) {
        size_t size = strlen(line);
        if (size < 2 || strcmp(line + size - 2, "\r\n") != 0)
            return "400 Bad Request";
        total += size;
        if (total > MAX_HEADERS)
            return "431 Request Header Fields Too Large";
        if (size == 2)
            return NULL;

        line[size - 2] = '\0';
        char *value = strchr(line, ':');
        if (value == NULL || value == line)
            return "400 Bad Request";
        *value++ = '\0';

        if (strcasecmp(line, "Transfer-Encoding") == 0)
            return "501 Not Implemented";
        if (strcasecmp(line, "Expect") == 0)
            return "417 Expectation Failed";
        if (strcasecmp(line, "Content-Length") != 0)
            continue;
        if (*has_length)
            return "400 Bad Request";

        value += strspn(value, " \t");
        size_t digits = strspn(value, "0123456789");
        if (digits == 0 || value[digits + strspn(value + digits, " \t")] != '\0')
            return "400 Bad Request";

        for (size_t i = 0; i < digits; i++) {
            *length = *length * 10 + (size_t)(value[i] - '0');
            if (*length > MAX_VALUE)
                return "413 Content Too Large";
        }
        *has_length = 1;
    }
    return "400 Bad Request";
}

static void process_request(FILE *input)
{
    int fd = fileno(input);
    char line[4096], method[16], target[1024], version[16], extra;
    if (fgets(line, sizeof line, input) == NULL)
        return;

    size_t size = strlen(line);
    if (size < 2 || strcmp(line + size - 2, "\r\n") != 0 ||
        sscanf(line, "%15s %1023s %15s %c", method, target, version, &extra) != 3 ||
        (strcmp(version, "HTTP/1.0") != 0 && strcmp(version, "HTTP/1.1") != 0)) {
        send_response(fd, "400 Bad Request", NULL);
        return;
    }

    size_t length = 0;
    int has_length = 0;
    const char *error = read_headers(input, &length, &has_length);
    if (error != NULL) {
        send_response(fd, error, NULL);
        return;
    }

    target[strcspn(target, "?")] = '\0';
    if (strncmp(target, "/kv/", 4) != 0 ||
        target[4] == '\0' || strchr(target + 4, '/') != NULL) {
        send_response(fd, "404 Not Found", NULL);
        return;
    }
    const char *key = target + 4;

    if (strcmp(method, "GET") == 0) {
        Entry *entry;
        pthread_mutex_lock(&table_mutex);
        HASH_FIND_STR(table, key, entry);
        int found = entry != NULL;
        char *value = found ? strdup(entry->value) : NULL;
        pthread_mutex_unlock(&table_mutex);

        const char *status = "404 Not Found";
        if (found)
            status = value ? "200 OK" : "500 Internal Server Error";
        send_response(fd, status, value);
        free(value);
    } else if (strcmp(method, "PUT") == 0) {
        if (!has_length) {
            send_response(fd, "411 Length Required", NULL);
            return;
        }

        Entry *entry = malloc(sizeof *entry);
        if (entry == NULL) {
            send_response(fd, "500 Internal Server Error", NULL);
            return;
        }
        entry->key = strdup(key);
        entry->value = malloc(length + 1);
        if (entry->key == NULL || entry->value == NULL) {
            free_entry(entry);
            send_response(fd, "500 Internal Server Error", NULL);
            return;
        }
        if (fread(entry->value, 1, length, input) != length ||
            memchr(entry->value, '\0', length) != NULL) {
            free_entry(entry);
            send_response(fd, "400 Bad Request", NULL);
            return;
        }
        entry->value[length] = '\0';

        Entry *old;
        pthread_mutex_lock(&table_mutex);
        HASH_FIND_STR(table, key, old);
        int replaced = old != NULL;
        int stored = 1;
        if (replaced) {
            char *previous = old->value;
            old->value = entry->value;
            entry->value = previous;
        } else {
            HASH_ADD_KEYPTR(hh, table, entry->key, strlen(entry->key), entry);
            stored = entry->hh.tbl != NULL;
        }
        pthread_mutex_unlock(&table_mutex);

        if (replaced || !stored)
            free_entry(entry);
        send_response(fd, stored ? "201 Created" : "500 Internal Server Error", NULL);
    } else if (strcmp(method, "DELETE") == 0) {
        Entry *entry;
        pthread_mutex_lock(&table_mutex);
        HASH_FIND_STR(table, key, entry);
        if (entry != NULL)
            HASH_DEL(table, entry);
        pthread_mutex_unlock(&table_mutex);

        if (entry != NULL)
            free_entry(entry);
        send_response(fd, "204 No Content", NULL);
    } else {
        send_response(fd, "405 Method Not Allowed", NULL);
    }
}

static void *worker(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&queue_mutex);
        while (task_count == 0 && !stopping)
            pthread_cond_wait(&queue_not_empty, &queue_mutex);
        if (task_count == 0 && stopping) {
            pthread_mutex_unlock(&queue_mutex);
            return NULL;
        }

        int fd = queue[head];
        head = (head + 1) % MAX_TASKS;
        task_count--;
        pthread_cond_signal(&queue_not_full);
        pthread_mutex_unlock(&queue_mutex);

        const struct timeval timeout = { .tv_sec = IO_TIMEOUT };
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) < 0 ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) < 0) {
            close(fd);
            continue;
        }

        FILE *input = fdopen(fd, "r");
        if (input == NULL) {
            close(fd);
            continue;
        }
        process_request(input);
        fclose(input);
    }
}

static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

int main(int argc, char *argv[])
{
    if (argc > 2) {
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return 1;
    }
    const char *port = argc == 2 ? argv[1] : "8080";

    /* Workers inherit the blocked signals. pselect unblocks them in main. */
    sigset_t stop_signals, wait_mask;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGINT);
    sigaddset(&stop_signals, SIGTERM);
    int error = pthread_sigmask(SIG_BLOCK, &stop_signals, &wait_mask);
    if (error != 0) {
        fprintf(stderr, "pthread_sigmask: %s\n", strerror(error));
        return 1;
    }
    sigdelset(&wait_mask, SIGINT);
    sigdelset(&wait_mask, SIGTERM);

    struct sigaction stop_action = { .sa_handler = request_stop };
    struct sigaction ignore_pipe = { .sa_handler = SIG_IGN };
    sigemptyset(&stop_action.sa_mask);
    sigemptyset(&ignore_pipe.sa_mask);
    if (sigaction(SIGINT, &stop_action, NULL) < 0 ||
        sigaction(SIGTERM, &stop_action, NULL) < 0 ||
        sigaction(SIGPIPE, &ignore_pipe, NULL) < 0) {
        perror("sigaction");
        return 1;
    }

    int listener = open_listener(port);
    if (listener < 0 || listener >= FD_SETSIZE) {
        fprintf(stderr, "Cannot listen on 127.0.0.1:%s\n", port);
        if (listener >= 0)
            close(listener);
        return 1;
    }
    if (fcntl(listener, F_SETFL, O_NONBLOCK) < 0) {
        perror("fcntl");
        close(listener);
        return 1;
    }

    pthread_t threads[WORKER_COUNT];
    size_t started = 0;
    int result = 0;
    for (; started < WORKER_COUNT; started++) {
        error = pthread_create(&threads[started], NULL, worker, NULL);
        if (error != 0) {
            fprintf(stderr, "pthread_create: %s\n", strerror(error));
            result = 1;
            break;
        }
    }

    if (result == 0)
        fprintf(stderr, "Listening on 127.0.0.1:%s\n", port);

    while (result == 0 && !stop_requested) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener, &readable);
        int ready = pselect(listener + 1, &readable, NULL, NULL, NULL, &wait_mask);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            perror("pselect");
            result = 1;
            break;
        }
        if (stop_requested)
            break;

        int fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED ||
                errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            perror("accept");
            result = 1;
            break;
        }
        if (fcntl(fd, F_SETFL, 0) < 0) {
            close(fd);
            continue;
        }

        pthread_mutex_lock(&queue_mutex);
        while (task_count == MAX_TASKS)
            pthread_cond_wait(&queue_not_full, &queue_mutex);
        queue[tail] = fd;
        tail = (tail + 1) % MAX_TASKS;
        task_count++;
        pthread_cond_signal(&queue_not_empty);
        pthread_mutex_unlock(&queue_mutex);
    }

    close(listener);
    pthread_mutex_lock(&queue_mutex);
    stopping = 1;
    pthread_cond_broadcast(&queue_not_empty);
    pthread_mutex_unlock(&queue_mutex);

    for (size_t i = 0; i < started; i++)
        pthread_join(threads[i], NULL);

    Entry *entry, *next;
    HASH_ITER(hh, table, entry, next) {
        HASH_DEL(table, entry);
        free_entry(entry);
    }
    pthread_cond_destroy(&queue_not_empty);
    pthread_cond_destroy(&queue_not_full);
    pthread_mutex_destroy(&queue_mutex);
    pthread_mutex_destroy(&table_mutex);
    return result;
}
