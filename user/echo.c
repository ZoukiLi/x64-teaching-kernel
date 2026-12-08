#include "lib.h"

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if ((i != 1 && print(1, " ")) || print(1, argv[i])) return 1;
    }
    return print(1, "\n") != 0;
}
