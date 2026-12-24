/*
 * air.h - the simulated radio between the station under test (sta_host.c)
 * and the simulated access points (simap.py, over a pipe). Whatever plays
 * the Wi-Fi device - the fake driver (fakedrv.c) or the simulated Intel card
 * (iwlsim.c) under the real Intel driver - sends and receives through it.
 */
#ifndef WIFI_TEST_AIR_H
#define WIFI_TEST_AIR_H
#include "../../../net/wifi/ieee80211.h"

void air_tx(const u8 *frame, int len);                       /* a frame leaves the antenna */
void air_scan(const wifi_scan_req *req, const u8 *probe, int probe_len);   /* a scan starts; the APs answer */
void air_event(const char *fmt, ...);                        /* a line for the test script ("join 6 02:..") */
/* installed by the device model: */
extern void (*air_rx)(const u8 *frame, int len, int chan, int rssi);
extern void (*air_scan_done)(void);
extern int air_channel;                                      /* where the radio listens (0 = everywhere, while scanning) */

wifi_dev *fakedrv_create(void);
wifi_dev *iwlsim_create(const char *profile);                /* "8265", "9260", "ax200", "ax210" */
void iwlsim_step(void);
void iwlsim_command(const char *c);                        /* "crash": the next command makes the firmware assert */
int  sim_errors(void);                                      /* protocol violations the simulated card saw */
#endif
