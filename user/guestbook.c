#include "lib.h"

// HTTP/1.0 / HTTP/1.1 子集：只发布 guest 操作者选定的文件，逐连接处理。
// 先收齐一条留言，再用一次 O_APPEND 写入，断开的连接不会留下半句。
enum { header_limit = 2048, message_limit = 512, idle_ms = 2400 };
static char request[header_limit + 1], message[message_limit + 1];
static int quitting;

static long receive(int fd, char *data, size_t size) {
    struct os_pollfd fds[2] = {{fd, OS_POLLIN, 0}, {0, OS_POLLIN, 0}};
    for (;;) {
        if (poll(fds, 2, idle_ms) <= 0) return -1;
        if (fds[1].revents) {
            char key;
            if (read(0, &key, 1) != 1 || key == 'q') { quitting = 1; return -1; }
        }
        if (fds[0].revents) return read(fd, data, size);
    }
}

static int header(int fd, const char *status, size_t length) {
    return print(fd, "HTTP/1.0 ") || print(fd, status) ||
           print(fd, "\r\nContent-Type: text/plain; charset=utf-8\r\nConnection: close\r\nContent-Length: ") ||
           print_uint(fd, length) || print(fd, "\r\n\r\n");
}

static void reply(int fd, const char *status, const char *body) {
    if (!header(fd, status, length(body))) print(fd, body);
}

static int lower(char c) { return c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c; }
static int field_is(const char *s, const char *key) {
    while (*key && lower(*s) == *key) { ++s; ++key; }
    return !*key && *s == ':';
}

static void show(int fd, const char *file) {
    int input = open(file, O_RDONLY);
    struct stat info;
    if (input < 0 || fstat(input, &info) || (info.st_mode & 0170000) != 0100000) {
        if (input >= 0) close(input);
        reply(fd, "500 Internal Server Error", "cannot read guest file\n");
        return;
    }
    if (!header(fd, "200 OK", (size_t)info.st_size)) {
        char bytes[512];
        size_t left = (size_t)info.st_size;
        while (left) {
            long n = read(input, bytes, left < sizeof(bytes) ? left : sizeof(bytes));
            if (n <= 0 || write_all(fd, bytes, (size_t)n)) break;
            left -= (size_t)n;
        }
    }
    close(input);
}

static void handle(int fd, const char *file) {
    size_t used = 0, end = 0;
    while (!end && used < header_limit) {
        long n = receive(fd, request + used, header_limit - used);
        if (n <= 0) return;
        size_t start = used > 3 ? used - 3 : 0;
        used += (size_t)n;
        for (size_t i = start; i + 3 < used; ++i) {
            if (request[i] == '\r' && request[i+1] == '\n' &&
                request[i+2] == '\r' && request[i+3] == '\n') { end = i + 4; break; }
        }
    }
    if (!end) { reply(fd, "431 Request Header Fields Too Large", "headers too large\n"); return; }
    for (size_t i = 0; i < end; ++i) if (!request[i]) goto bad;
    // 按行拆分之前记录正文位置；TCP 可能一次交付报头和部分正文。
    request[end-2] = 0;
    char *line = request;
    char *next = line;
    while (*next && *next != '\r') ++next;
    if (!*next) goto bad;
    *next = 0;
    next += 2;
    char *route = line;
    while (*route && *route != ' ') ++route;
    if (!*route) goto bad;
    *route++ = 0;
    char *version = route;
    while (*version && *version != ' ') ++version;
    if (!*version) goto bad;
    *version++ = 0;
    if (!same(version, "HTTP/1.0") && !same(version, "HTTP/1.1")) goto bad;
    if (!same(route, "/")) { reply(fd, "404 Not Found", "use /\n"); return; }
    if (same(line, "GET")) { show(fd, file); return; }
    if (!same(line, "POST")) { reply(fd, "501 Not Implemented", "use GET or POST\n"); return; }

    long count = -1;
    while (*next) {
        char *field = next;
        while (*next && *next != '\r') ++next;
        if (!*next || next[1] != '\n') goto bad;
        *next = 0;
        next += 2;
        if (field_is(field, "transfer-encoding")) goto bad;
        if (!field_is(field, "content-length")) continue;
        if (count >= 0) goto bad;
        char *p = field + sizeof("content-length:") - 1;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p < '0' || *p > '9') goto bad;
        count = 0;
        while (*p >= '0' && *p <= '9') {
            count = count * 10 + (*p++ - '0');
            if (count > message_limit) { reply(fd, "413 Content Too Large", "max 512 bytes\n"); return; }
        }
        while (*p == ' ' || *p == '\t') ++p;
        if (*p) goto bad;
    }
    if (count < 0) { reply(fd, "411 Length Required", "send Content-Length\n"); return; }
    size_t size = (size_t)count, copied = used - end;
    if (copied > size) copied = size;
    for (size_t i = 0; i < copied; ++i) message[i] = request[end+i];
    while (copied < size) {
        long n = receive(fd, message + copied, size - copied);
        if (n <= 0) { if (!quitting) goto bad; return; }
        copied += (size_t)n;
    }
    if (size && message[size-1] == '\n') --size;
    if (size && message[size-1] == '\r') --size;
    if (!size) goto bad;
    for (size_t i = 0; i < size; ++i)
        if ((unsigned char)message[i] < 32 || message[i] == 127) goto bad;
    message[size++] = '\n';
    int output = open(file, O_WRONLY | O_APPEND);
    if (output < 0 || write(output, message, size) != (long)size) {
        if (output >= 0) close(output);
        reply(fd, "500 Internal Server Error", "append failed\n");
        return;
    }
    close(output);
    reply(fd, "201 Created", "saved\n");
    return;
bad:
    reply(fd, "400 Bad Request", "expected one text message\n");
}

int main(int argc, char **argv) {
    if (argc != 2) { print(2, "usage: guestbook FILE\n"); return 1; }
    int listener = bound_socket(SOCK_STREAM, 7000);
    if (listener < 0) { print(2, "guestbook: start with make net-shell\n"); return 1; }
    int file = open(argv[1], O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (file < 0) { print(2, "guestbook: cannot open file\n"); return 1; }
    close(file);
    print(1, "guestbook ready on TCP 7000 (q to quit)\n");
    while (!quitting) {
        struct os_pollfd fds[2] = {{0, OS_POLLIN, 0}, {listener, OS_POLLIN, 0}};
        if (poll(fds, 2, -1) < 0) return 1;
        if (fds[0].revents) {
            char key;
            if (read(0, &key, 1) != 1 || key == 'q') break;
        }
        if (fds[1].revents) {
            int fd = accept(listener, NULL, NULL);
            if (fd >= 0) { handle(fd, argv[1]); close(fd); }
        }
    }
    close(listener);
    return 0;
}
