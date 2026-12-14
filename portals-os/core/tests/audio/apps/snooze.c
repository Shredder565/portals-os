/* snooze.c MS - sleeps (the audio tests use it to let the sound card go idle:
 * the mixer stops the stream and puts the codec into D3 after 3 s). */
#include <windows.h>
#include <stdlib.h>
int main(int argc, char **argv) { Sleep(argc > 1 ? atoi(argv[1]) : 1000); return 0; }
