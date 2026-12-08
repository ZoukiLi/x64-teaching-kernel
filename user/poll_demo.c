#include "lib.h"

static struct os_task_io rows[OS_TASK_LIMIT];

static struct os_task_io* snapshot(long pid) {
    long count = task_io(rows, OS_TASK_LIMIT);
    for (long i = 0; i < count; ++i) if (rows[i].task.pid == pid) return &rows[i];
    return NULL;
}

// 同一线程同时等 UDP 端口和 TCP 监听 fd；连接建立后改为等 TCP 字节。
static int network_demo(void) {
    int udp = (int)bound_socket(SOCK_DGRAM, 7000), listener = (int)bound_socket(SOCK_STREAM, 7000);
    if (udp < 0 || listener < 0) return 20;
    struct os_pollfd fds[] = {{udp, OS_POLLIN, 0}, {listener, OS_POLLIN, 0}};
    print(1, "network poll ready on 7000\n");
    for (;;) {
        if (poll(fds, 2, -1) < 1) return 21;
        if (fds[0].revents & OS_POLLIN) {
            struct os_sockaddr_in peer;
            unsigned len = sizeof(peer);
            char data[OS_UDP_PAYLOAD];
            long size = recvfrom(udp, data, sizeof(data), 0, &peer, &len);
            if (size < 0 || sendto(udp, data, (size_t)size, 0, &peer, len) != size) return 22;
        }
        if (!fds[1].revents) continue;
        if (fds[1].fd == listener) {
            long stream = accept(listener, NULL, NULL);
            if (stream < 0) return 23;
            fds[1].fd = (int)stream;
        } else {
            char data[128];
            long n = read(fds[1].fd, data, sizeof(data));
            if (!n) break;
            if (n < 0 || write_all(fds[1].fd, data, (size_t)n)) return 24;
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && same(argv[1], "net")) return network_demo();
    int a[2], b[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, a) || socketpair(AF_UNIX, SOCK_STREAM, 0, b)) return 1;
    long parent = call1(SYS_GETPID, 0);
    long child = fork();
    if (child < 0) return 2;
    if (child == 0) {
        // 先看到父进程真的进入 I/O 等待，再只写第二个 socket。
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            struct os_task_io* row = snapshot(parent);
            if (row && row->task.state == OS_TASK_WAIT_IO)
                exit(write(b[1], "X", 1) == 1 ? 0 : 3);
            sleep_ticks(1);
        }
        exit(4);
    }

    struct os_pollfd fds[] = {{a[0], OS_POLLIN, 0}, {b[0], OS_POLLIN, 0}};
    struct os_task_io* row = snapshot(parent);
    if (!row) return 5;
    uint64_t blocks = row->blocks, wakes = row->wakes;
    if (poll(fds, 2, -1) != 1 || fds[0].revents || fds[1].revents != OS_POLLIN) return 6;
    row = snapshot(parent);
    if (!row || row->blocks != blocks + 1 || row->wakes != wakes + 1) return 7;
    // 水平触发：数据留在队列里，再次 poll 仍就绪。
    if (poll(fds, 2, 0) != 1) return 8;
    int status;
    if (waitpid(child, &status, 0) != child || status || close(b[1])) return 9;
    if (poll(fds, 2, 0) != 1 || fds[1].revents != (OS_POLLIN | OS_POLLHUP)) return 10;
    char c;
    if (read(b[0], &c, 1) != 1 || c != 'X' || read(b[0], &c, 1) != 0) return 11;
    if (poll(fds, 2, 0) != 1 || fds[1].revents != OS_POLLHUP) return 12;
    close(b[0]);
    if (poll(fds, 2, 0) != 1 || fds[1].revents != OS_POLLNVAL) return 13;
    fds[1].fd = -1;
    long start = uptime_ticks();
    if (poll(fds, 2, 2 * OS_TICK_NS / 1000000) != 0 || uptime_ticks() - start < 2) return 14;
    int pipefd[2];
    if (pipe(pipefd) || close(pipefd[1])) return 15;
    fds[0].fd = pipefd[0];
    if (poll(fds, 1, 0) != 1 || fds[0].revents != OS_POLLHUP) return 16;
    print(1, "poll: second fd ready, blocks +1 wakes +1, HUP and timeout ok\n");
    return 0;
}
