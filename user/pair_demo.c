#include "lib.h"

// 父子进程各保留一端。dup 副本仍能发送，最后一个写端关闭后，读端得到 EOF。
int main(void) {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) < 0) return 1;
    long child = fork();
    if (child < 0) return 1;
    char word[4];
    if (child == 0) {
        close(ends[0]);
        if (read(ends[1], word, 4) != 4 || word[0] != 'p' || word[1] != 'i' ||
            word[2] != 'n' || word[3] != 'g') exit(2);
        long alias = dup(ends[1]);
        close(ends[1]);
        if (alias < 0 || write_all(alias, "pong", 4) < 0) exit(3);
        close(alias);
        exit(0);
    }
    close(ends[1]);
    if (write_all(ends[0], "ping", 4) < 0 || read(ends[0], word, 4) != 4 ||
        word[0] != 'p' || word[1] != 'o' || word[2] != 'n' || word[3] != 'g' ||
        read(ends[0], word, 1) != 0 || write(ends[0], "!", 1) != -1) return 4;
    close(ends[0]);
    int status = -1;
    if (waitpid(child, &status, 0) != child || status != 0) return 5;
    print(1, "socketpair: ping -> pong, last close -> EOF\n");
    return 0;
}
