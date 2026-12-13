/* input.c - reads one line from standard input (the keyboard or the serial
 * port) and prints it back with the program's first argument. */
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    char line[128];
    printf("Type a line: ");
    fflush(stdout);
    if (!fgets(line, sizeof line, stdin)) { puts("RESULT input FAIL no input"); return 1; }
    line[strcspn(line, "\r\n")] = 0;
    printf("RESULT input %s line=[%s]\n", argc > 1 ? argv[1] : "-", line);
    return 0;
}
