#include "lib.h"

static int probe_host(const char* text) {
    unsigned port = 0;
    while (*text >= '0' && *text <= '9' && port < 65536)
        port = port * 10 + (unsigned)(*text++ - '0');
    if (*text || !port || port > 65535) return 1;
    long fd = bound_socket(SOCK_DGRAM, 7001);
    struct os_sockaddr_in peer = {AF_INET, __builtin_bswap16((uint16_t)port), __builtin_bswap32(0x0a000202), {0}};
    struct os_sockaddr_in from;
    unsigned len = sizeof(from);
    char reply[4];
    if (fd < 0 || sendto(fd, "ping", 4, 0, &peer, sizeof(peer)) != 4 ||
        recvfrom(fd, reply, sizeof(reply), 0, &from, &len) != 4 ||
        from.addr != peer.addr || from.port != peer.port || __builtin_memcmp(reply, "ping", 4)) return 2;
    close(fd);
    print(1, "guest received host UDP echo\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 3 && same(argv[1], "probe")) return probe_host(argv[2]);
    if (argc != 2 || (!same(argv[1], "udp") && !same(argv[1], "tcp"))) {
        print(2, "usage: netecho udp|tcp; netecho probe HOST_PORT\n");
        return 1;
    }
    if (same(argv[1], "udp")) {
        long fd = bound_socket(SOCK_DGRAM, 7000);
        if (fd < 0) return 1;
        print(1, "UDP ready on 7000 (echo; send 'quit' to finish)\n");
        for (;;) {
            struct os_sockaddr_in peer;
            unsigned len = sizeof(peer);
            char data[OS_UDP_PAYLOAD];
            long n = recvfrom(fd, data, sizeof(data), 0, &peer, &len);
            if (n < 0 || sendto(fd, data, (size_t)n, 0, &peer, len) != n) return 2;
            if (n == 4 && !__builtin_memcmp(data, "quit", 4)) break;
        }
        close(fd);
    } else {
        long listener = bound_socket(SOCK_STREAM, 7000);
        if (listener < 0) return 1;
        print(1, "TCP ready on 7000 (one connection)\n");
        long fd = accept(listener, NULL, NULL);
        if (fd < 0) return 2;
        close(listener);
        // read 可能把一次发送拆开，也可能合并；回显按字节计，直到对端 FIN。
        unsigned char bytes[400];
        long n;
        while ((n = read(fd, bytes, sizeof(bytes))) > 0)
            if (write_all(fd, bytes, (size_t)n) < 0) return 3;
        close(fd);
        if (n < 0) return 4;
        print(1, "TCP application saw EOF\n");
    }
    return 0;
}
