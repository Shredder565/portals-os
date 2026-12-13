#include <stdio.h>
#include <string.h>
#include <stdlib.h>
int main(void) {
    char buf[64];
    strcpy(buf, "Portals");
    strcat(buf, " Core");
    int ok = 1;
    ok &= strlen(buf) == 12;
    ok &= strcmp(buf, "Portals Core") == 0;
    ok &= strncmp(buf, "Portals OS", 7) == 0;
    ok &= strchr(buf, 'C') == buf + 8;
    ok &= strstr(buf, "Core") == buf + 8;
    ok &= atoi("  -1234xyz") == -1234;
    ok &= memcmp("abc", "abd", 3) < 0;
    char tmp[16];
    snprintf(tmp, sizeof tmp, "%05d|%-3s|%c", 42, "x", 'z');
    ok &= strcmp(tmp, "00042|x  |z") == 0;
    sprintf(tmp, "%x/%X", 0xbeef, 0xBEEF);
    ok &= strcmp(tmp, "beef/BEEF") == 0;
    printf("buf=\"%s\" len=%zu tmp=%s\n", buf, strlen(buf), tmp);
    printf("RESULT strings %s\n", ok ? "OK" : "FAIL");
    return 0;
}
