#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <stdint.h>

#define RIO_BUFSIZE 8192
#define MAXLINE 8192

typedef struct {
    int fd;
    ssize_t cnt;             /* 缓冲区中尚未读取的字节数 */
    char *next;             /* 下一个待读取字节 */
    char buf[RIO_BUFSIZE];
} rio_t;

typedef struct {
    const char *filename;
    int status;
    long long max_lines;    /* -1 表示不限制 */
    off_t offset;           /* 字节偏移量 */
} options_t;

static void rio_readinitb(rio_t *rp, int fd)
{
    rp->fd = fd;
    rp->cnt = 0;
    rp->next = rp->buf;
}

/* 缓冲区空时调用 read 补充数据；EINTR 重试。
 * 返回实际复制字节数，EOF 返回 0，错误返回 -1。
 * 必须处理 read 的短计数，不能假设一次填满缓冲区。 */
static ssize_t rio_read(rio_t *rp, char *dst, size_t n)
{
    if (n == 0)
        return 0;

    /* 只在缓冲区为空时补充；成功读到一批数据即可。 */
    while (rp->cnt == 0) {
        ssize_t r = read(rp->fd, rp->buf, sizeof(rp->buf));
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            return 0;

        rp->cnt = r;
        rp->next = rp->buf;
    }

    /* 交给调用者的数量不能超过缓冲区中的有效数据量。 */
    size_t count = n;
    if (count > (size_t)rp->cnt)
        count = (size_t)rp->cnt;

    memcpy(dst, rp->next, count);
    rp->cnt -= (ssize_t)count;
    rp->next += count;
    return (ssize_t)count;
}

/*对于这个函数正常读到的完整行，通常以 '\n', '\0' 结尾：
- '\n' 是从文件中读到的换行符。
- '\0' 是函数额外添加的字符串结束标志。
末尾补上的 '\0' 不计入返回的读取长度，但占用数组的一个字节。*/
static ssize_t rio_readlineb(rio_t *rp, void *usrbuf, size_t maxlen)
{
    char *dst = usrbuf;
    size_t len = 0;
    int overflow = 0;
    char c;
    ssize_t n;

    if (maxlen < 2) {
        if (maxlen > 0)
            dst[0] = '\0';
        errno = EINVAL;
        return -1;
    }
    dst[0] = '\0';
    for (;;) {
        n = rio_read(rp, &c, 1);
        if (n < 0) {
            dst[0] = '\0';
            return -1;
        }

        if (n == 0) {
            dst[len] = '\0';
            if (overflow) {
                dst[0] = '\0';
                return -2;
            }
            return (ssize_t)len;
        }

        if (len < maxlen - 1)
            dst[len++] = c;
        else
            overflow = 1;/*标记超长*/

        if (c == '\n') {
            if (!overflow) {
                dst[len] = '\0';
                return (ssize_t)len;
            }
            dst[0] = '\0';
            return -2; /* A complete oversized line was discarded. */
        }
    }
}


static int parse_args(int argc, char **argv, options_t *opt)
{
    *opt = (options_t){NULL, 404, -1, 0};

    if (argc < 2)
        return -1;

    int i = 1;

    while (i < argc - 1) {
        const char *arg = argv[i];

        /* 选项必须恰好是 -s、-n 或 -o */
        if (arg[0] != '-' || arg[1] == '\0' ||
            arg[2] != '\0')
            return -1;

        char option = arg[1];
        if (option != 's' && option != 'n' && option != 'o')
            return -1;

        /* 选项后必须有数值，还要为最后的文件名留位置 */
        if (i + 1 >= argc - 1)
            return -1;

        const char *value = argv[i + 1];

        /* 要求参数是非空的十进制非负整数 */
        if (*value == '\0')
            return -1;

        for (const char *p = value; *p != '\0'; ++p) {
            if (*p < '0' || *p > '9')
                return -1;
        }

        char *end;
        errno = 0;
        long long number = strtoll(value, &end, 10);

        if (errno == ERANGE || *end != '\0')
            return -1;

        switch (option) {
        case 's':
            if (number < 100 || number > 599)
                return -1;
            opt->status = (int)number;
            break;

        case 'n':
            opt->max_lines = number;
            break;

        case 'o': {
            off_t offset = (off_t)number;

            /* 检查转换到 off_t 后是否超出其范围 */
            if (offset < 0 ||
                (uintmax_t)offset != (uintmax_t)number)
                return -1;

            opt->offset = offset;
            break;
        }
        }

        i += 2;  /* 跳过选项及其数值 */
    }

    if (argv[i][0] == '\0' || argv[i][0] == '-')
        return -1;

    opt->filename = argv[i];
    return 0;
}

/* 定位请求两侧的双引号，在后面解析状态码，
 * 再从请求中提取 method、URL、HTTP/version。
 * 日志中存在空请求 ""，不能假定每行都有 GET。
 * 返回 1 表示解析成功，0 表示格式异常。
 * 空请求可统计状态码，并使用占位 URL（如 "-")。 */
static int parse_log_line(const char *line, int *status,
                          char *url, size_t url_size)
{
    if (url_size == 0)
        return 0;

    const char *left = strchr(line, '"');
    if (left == NULL)
        return 0;
    const char *right = strchr(left + 1, '"');
    if (right == NULL)
        return 0;

    const char *start = right + 1;
    if (*start != ' ' && *start != '\t')
        return 0;
    while (*start == ' ' || *start == '\t')
        ++start;
    if (*start < '0' || *start > '9')
        return 0;

    char *end;
    errno = 0;
    long code = strtol(start, &end, 10);
    if (errno == ERANGE || code < 100 || code > 599)
        return 0;
    if (*end != '\0' && *end != ' ' && *end != '\t' &&
        *end != '\r' && *end != '\n')
        return 0;

    size_t len = (size_t)(right - left - 1);
    if (len == 0) {
        if (url_size < 2)
            return 0;
        strcpy(url, "-");
        *status = (int)code;
        return 1;
    }

    char request[MAXLINE];
    if (len >= sizeof(request))
        return 0;
    memcpy(request, left + 1, len);
    request[len] = '\0';

    char method[MAXLINE], path[MAXLINE], version[MAXLINE];
    char extra;
    int count = sscanf(request, "%8191s %8191s %8191s %c",
                       method, path, version, &extra);
    if (count != 3)
        return 0;

    size_t path_len = strlen(path);
    if (path_len >= url_size)
        return 0;
    memcpy(url, path, path_len + 1);
    *status = (int)code;
    return 1;
}

int main(int argc, char **argv)
{
    options_t opt;
    if (parse_args(argc, argv, &opt) < 0) {
        fprintf(stderr, "Usage: %s [-s status] [-n N] [-o offset] logfile\n", argv[0]);
        return EXIT_FAILURE;
    }

    int fd = open(opt.filename, O_RDONLY);
    if (fd < 0) {
        perror("open");
        return EXIT_FAILURE;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        perror("fstat");
        close(fd);
        return EXIT_FAILURE;
    }
    if (!S_ISREG(st.st_mode) || opt.offset > st.st_size) {
        fprintf(stderr, "Expected a regular file and an offset within its size\n");
        close(fd);
        return EXIT_FAILURE;
    }

    int discard = 0;
    if (lseek(fd, opt.offset > 0 ? opt.offset - 1 : 0,
              SEEK_SET) == (off_t)-1) {
        perror("lseek");
        close(fd);
        return EXIT_FAILURE;
    }

    rio_t rio;
    rio_readinitb(&rio, fd);
    if (opt.offset > 0) {
        char prev;
        ssize_t n = rio_read(&rio, &prev, 1);
        if (n != 1) {
            if (n < 0)
                perror("read");
            else
                fprintf(stderr, "File changed while positioning\n");
            close(fd);
            return EXIT_FAILURE;
        }
        discard = prev != '\n';
    }
    if (discard) {
        char c;
        ssize_t n;
        while ((n = rio_read(&rio, &c, 1)) > 0 && c != '\n')
            ;
        if (n < 0) {
            perror("read");
            close(fd);
            return EXIT_FAILURE;
        }
    }
    char line[MAXLINE], url[MAXLINE];
    long long lines = 0, matches = 0;
    int failed = 0;
    while (opt.max_lines < 0 || lines < opt.max_lines) {
        ssize_t n = rio_readlineb(&rio, line, sizeof(line));
        if (n == -1) {
            perror("rio_readlineb");
            failed = 1;
            break;
        }
        if (n == 0) break;
        ++lines;
        if (n == -2)
            continue;
        int status;
        if (parse_log_line(line, &status, url, sizeof(url)) && status == opt.status) {
            ++matches;
            if (printf("%s\n", url) < 0) {
                perror("stdout");
                failed = 1;
                break;
            }
        }
    }

    if (fflush(stdout) == EOF) {
        perror("stdout");
        failed = 1;
    }
    if (!failed)
        fprintf(stderr, "lines=%lld status=%d count=%lld\n", lines, opt.status, matches);
    if (close(fd) < 0) {
        perror("close");
        failed = 1;
    }
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
