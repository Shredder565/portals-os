/* the fake-driver-only build of sta_host has no simulated Intel card */
#include "air.h"
wifi_dev *iwlsim_create(const char *profile) { (void)profile; return NULL; }
void iwlsim_step(void) { }
void iwlsim_command(const char *c) { (void)c; }
int sim_errors(void) { return 0; }
