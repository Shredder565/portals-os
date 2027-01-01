/*
 * netdrv.h - what the NIC drivers share.
 */
#ifndef PORTALS_NETDRV_H
#define PORTALS_NETDRV_H

#include "../../net/net.h"

int virtio_net_start(pci_dev_t *pci);       /* 0 if the card is up */
int e1000_start(pci_dev_t *pci);
int rtl8139_start(pci_dev_t *pci);
int rtl8168_start(pci_dev_t *pci);
int rtl8125_start(pci_dev_t *pci);

netif *netdrv_new_if(const char *driver, void *drv);   /* "eth0", "eth1", ...; not added yet */
void   netdrv_register(netif *nif);                    /* add to the stack, log it, start DHCP */
/* S3 (kapi.h pm_register): start(nif) programs the reset card with the rings it has, 0 = ok. */
void   netdrv_pm(netif *nif, pci_dev_t *pci, void (*stop)(netif *nif), int (*start)(netif *nif));
void   netdrv_irq(int vector, void *ctx);              /* interrupt that needs no acknowledging: wake the stack */

#endif
