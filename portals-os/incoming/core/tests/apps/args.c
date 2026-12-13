#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    for (int i = 0; i < argc; i++) printf("argv[%d] = %s\n", i, argv[i]);
    if (argc == 4 && strcmp(argv[1], "one") == 0 && strcmp(argv[2], "two words") == 0 &&
        strcmp(argv[3], "three") == 0)
        printf("RESULT args OK argc=%d\n", argc);
    else
        printf("RESULT args FAIL argc=%d\n", argc);
    return 0;
}
