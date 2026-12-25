#ifndef SIM_WS_H
#define SIM_WS_H
#include "sim.h"
#include "drv.h"
struct gen9_winsys;
struct gen9_winsys *sim_winsys(void);
void sim_attach(pgl_driver *d);          /* count this driver; the first call registers a report at exit (stdout, or appended to $PGL_GEN9_REPORT). PGL_GEN9_DUMP=DIR: every kernel, batch and state structure */
const gen9_sim *sim_total(void);         /* counters of every simulated GPU of this run */
#endif
