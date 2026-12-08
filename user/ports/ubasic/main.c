#include "../runtime.h"
#include "ubasic.h"

// 留出最后一行的换行和字符串结束符，脚本一次读入供 GOTO 回跳。
static char program[125 * 512 + 2];

int main(int argc, char **argv) {
    if (argc != 2) { print(2, "usage: ubasic FILE\n"); return 1; }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { print(2, "ubasic: cannot open script\n"); return 1; }
    size_t used = 0;
    long n;
    while ((n = read(fd, program + used, sizeof(program) - 1 - used)) > 0)
        used += (size_t)n;
    close(fd);
    if (n < 0 || used > sizeof(program) - 2) return 1;
    size_t end = 0;
    for (size_t i = 0; i < used; ++i) {
        if (!program[i]) { print(2, "ubasic: expected text\n"); return 1; }
        if (program[i] != '\r') program[end++] = program[i];
    }
    if (end && program[end-1] != '\n') program[end++] = '\n';
    program[end] = 0;
    ubasic_init(program);
    while (!ubasic_finished()) ubasic_run();
    return 0;
}
