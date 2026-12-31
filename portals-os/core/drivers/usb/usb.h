/*
 * usb.h - the Portals USB stack: what the host controller drivers (xhci.c,
 * ehci.c, uhci.c, ohci.c), the USB core (usb.c: enumeration, hubs, the USB
 * thread) and the class drivers (hid.c, msc.c, xpad.c, uac.c) share.
 *
 * Layers:
 *   host controller driver  --usb_hc_ops-->  usb.c  <--usb_class--  class drivers
 *
 * A host controller is just a usb_hc_ops table: usb.c knows nothing about
 * xHCI rings or EHCI queue heads. Controllers where the device address is
 * chosen by software (EHCI/UHCI/OHCI) use usb_set_address() in dev_add;
 * xHCI's Address Device command picks it itself (the slot id is hcaddr).
 *
 * Threads and contexts:
 *   - The controller's interrupt handler processes its event ring: it wakes
 *     threads waiting for a transfer, and runs interrupt-endpoint callbacks
 *     (usb_intr_cb: HID reports, hub status changes) - so callbacks run in
 *     interrupt context: no blocking, no kprintf.
 *   - One kernel thread, "usb", does everything that blocks: port changes
 *     (root ports and hub ports), enumeration, class driver probe and
 *     disconnect, and work deferred with usb_defer() (e.g. keyboard LEDs).
 *   - Synchronous transfers (usb_control, usb_bulk) may be called from any
 *     thread context; they sleep until the interrupt says the transfer is
 *     done (they also look at the event ring themselves if an interrupt
 *     seems lost, so a machine without working MSI still makes progress).
 *
 *   - Isochronous transfers (usb_iso_open): the controller keeps `packets`
 *     packets queued and calls the client from interrupt context: fill() for
 *     the next OUT packet, done() when a packet was sent or received. The
 *     endpoint belongs to an alternate setting the class driver chooses: it makes
 *     the usb_ep itself, opens it, then sends SET_INTERFACE.
 *
 * Out of scope so far: streams (UAS), USB 3 hubs' SuperSpeed half, power
 * management (suspend / LPM).
 */
#ifndef PORTALS_USB_H
#define PORTALS_USB_H
#include "../../src/kapi.h"

/* Speeds: the xHCI PORTSC numbering (every controller driver uses it). */
#define USB_SPEED_FULL  1
#define USB_SPEED_LOW   2
#define USB_SPEED_HIGH  3
#define USB_SPEED_SUPER 4
#define USB_SPEED_SUPERPLUS 5

/* Errors (negative return values of transfers). */
#define USB_EIO      (-1)          /* transaction error, babble ... */
#define USB_ESTALL   (-2)          /* the device answered STALL */
#define USB_ETIMEOUT (-3)
#define USB_EGONE    (-4)          /* unplugged */
#define USB_ENOMEM   (-5)

/* Standard requests and descriptors. */
#define USB_DIR_IN   0x80
#define USB_RT_STD_DEV   0x00
#define USB_RT_STD_IF    0x01
#define USB_RT_STD_EP    0x02
#define USB_RT_CLASS_IF  0x21
#define USB_RT_CLASS_DEV 0x20
#define USB_RT_CLASS_OTHER 0x23     /* hub port requests */
#define USB_REQ_GET_STATUS     0
#define USB_REQ_CLEAR_FEATURE  1
#define USB_REQ_SET_FEATURE    3
#define USB_REQ_GET_DESCRIPTOR 6
#define USB_REQ_SET_CONFIGURATION 9
#define USB_REQ_SET_INTERFACE  11
#define USB_DT_DEVICE    1
#define USB_DT_CONFIG    2
#define USB_DT_STRING    3
#define USB_DT_INTERFACE 4
#define USB_DT_ENDPOINT  5
#define USB_DT_SS_EP_COMP 0x30
#define USB_DT_HID       0x21
#define USB_DT_REPORT    0x22
#define USB_DT_HUB       0x29
#define USB_EP_CONTROL 0
#define USB_EP_ISOC    1
#define USB_EP_BULK    2
#define USB_EP_INTR    3

#define USB_MAX_EPS    30
#define USB_MAX_IFS    8

struct usb_dev;
struct usb_hc;
struct usb_hub;

typedef struct usb_ep {
    u8  addr;                       /* bEndpointAddress (bit 7 = IN) */
    u8  type;                       /* USB_EP_* */
    u16 mps;                        /* max packet size */
    u8  interval;                   /* bInterval */
    u8  mult, burst;                /* high-bandwidth / SuperSpeed burst */
    struct usb_dev *dev;
    void *hcpriv;                   /* the controller's endpoint state */
} usb_ep;

typedef struct usb_class usb_class;

typedef struct usb_iface {
    u8  num, alt, cls, sub, proto, n_ep;
    usb_ep *ep[8];
    u16 off, end;                   /* its descriptors: dev->cfg[off .. end) (interface descriptor first) */
    const usb_class *drv;           /* the class driver that claimed it */
    void *drvdata;
} usb_iface;

typedef struct usb_dev {
    struct usb_hc *hc;
    struct usb_dev *parent;         /* the hub it is plugged into, NULL on a root port */
    struct usb_dev *next;           /* all devices (usb.c) */
    u8  port;                       /* port on the parent hub, or the root port number */
    u8  root_port, speed, depth;    /* depth 0 = on a root port */
    u32 route;                      /* xHCI route string */
    u8  tt_slot, tt_port, tt_mtt;   /* transaction translator (LS/FS behind a HS hub); slot = the hub's hcaddr */
    u8  hcaddr;                     /* xHCI slot id; the USB address on EHCI/UHCI/OHCI */
    int id;                         /* number for logs and the shell ("usb 3") */
    volatile int gone;              /* unplugged: transfers fail with USB_EGONE */
    u8  desc[18];                   /* device descriptor */
    u8 *cfg; u16 cfg_len;           /* configuration descriptor (all of it) */
    char product[48], path[24];     /* product string, "port 4.1" */
    usb_ep ep0;
    usb_ep eps[USB_MAX_EPS]; int n_eps;
    usb_iface ifs[USB_MAX_IFS]; int n_ifs;
    struct usb_hub *hub;            /* if it is a hub */
    kevent_t ctl_lock;              /* one control transfer at a time */
    void *hcpriv;
} usb_dev;

/* Interrupt-endpoint callback: runs in interrupt context (see above). len < 0 = error. */
typedef void (*usb_intr_cb)(usb_ep *ep, void *ctx, const u8 *data, int len);

/* The user of an isochronous endpoint. Both run in interrupt context with the controller locked: no usb_* calls but usb_defer. */
typedef struct usb_iso_client {
    int  (*fill)(void *ctx, u8 *buf, int max);              /* OUT: the next packet; returns its length (0: an empty packet) */
    void (*done)(void *ctx, const u8 *data, int len);       /* OUT: len bytes went out (data NULL); IN: len bytes came; < 0: the packet was lost */
    void *ctx;
} usb_iso_client;

typedef struct usb_hc_ops {
    /* Root ports (1-based). port_status: 1 if a device is connected; *changed = the
     * connection changed since the last call (change bits are cleared).
     * port_reset: reset/enable the port; returns USB_SPEED_*, 0 if the device is not
     * ours (EHCI gave a low/full-speed device to its companion controller) or < 0.
     * Both block. */
    int  (*port_status)(struct usb_hc *hc, int port, int *changed);
    int  (*port_reset)(struct usb_hc *hc, int port);
    int  (*dev_add)(usb_dev *d);                     /* give it an address; EP0 usable */
    int  (*ep0_mps)(usb_dev *d, u16 mps);
    int  (*configure)(usb_dev *d);                   /* set up every endpoint in d->eps */
    int  (*hub_set)(usb_dev *d, int nports, int ttt, int mtt);
    int  (*control)(usb_dev *d, const u8 setup[8], void *data, u16 len, u32 timeout_ms);
    int  (*bulk)(usb_ep *ep, void *data, u32 len, u32 timeout_ms);
    int  (*intr_start)(usb_ep *ep, u16 len, usb_intr_cb cb, void *ctx);
    void (*dev_gone)(usb_dev *d);                    /* abort all transfers, stop callbacks */
    void (*dev_remove)(usb_dev *d);                  /* free the address and controller state */
    /* iso_open: uep->dev, addr, type, mps, mult, interval are set; reserves the bandwidth and starts (thread context). iso_close: no
     * callback runs any more when it returns; also for a device that is gone. */
    int  (*iso_open)(usb_ep *ep, int packets, const usb_iso_client *c);
    void (*iso_close)(usb_ep *ep);
    void (*stop)(struct usb_hc *hc);                 /* S3: no device is left; halt, no interrupts */
    int  (*start)(struct usb_hc *hc);                /* after S3 (or a refusal): reset, program, run */
} usb_hc_ops;

typedef struct usb_hc {
    const usb_hc_ops *ops;
    void *priv;
    int  id, nports;
    char name[16], info[96];
    volatile u64 irqs;              /* interrupts handled */
    volatile u64 pending[4];        /* root ports with a change (bit n = port n) */
    u32 addr_used[4];               /* USB addresses given out by usb_set_address (bit n = address n) */
    usb_dev *root[256];
    u8  fails[256];
    volatile int off;               /* S3: ports are not looked at */
    kevent_t pm_ev;
    pm_dev_t pm;
} usb_hc;

struct usb_class {
    const char *name;
    int  (*probe)(usb_dev *d, usb_iface *intf);      /* 0 = claimed (usb thread; may block) */
    void (*disconnect)(usb_dev *d, usb_iface *intf); /* the device is gone (usb thread) */
    void (*describe)(usb_dev *d, usb_iface *intf, char *buf, int size);   /* for the "usb" command */
};

/* ---- usb.c: for host controller drivers ---- */
usb_hc *usb_hc_register(const usb_hc_ops *ops, void *priv, int nports, const char *kind);
void    usb_pm_register(usb_hc *hc, pci_dev_t *pci);   /* S3: the controller has ops->stop and start */
void    usb_port_changed(usb_hc *hc, int port);      /* any context (interrupt handler) */
void    usb_publish(void *unused);                   /* the list of devices for Settings (usb thread: usb_defer) */
void    usb_settle(u64 timeout_ms);                  /* wait until enumeration is idle */
/* dev_add helpers for controllers without an Address Device command: give d a
 * free address 1..127 (SET_ADDRESS sent through ops->control while d->hcaddr
 * is still 0; then d->hcaddr = the address) and give it back. */
int     usb_set_address(usb_dev *d);
void    usb_free_address(usb_dev *d);
/* ehci.c: set up the EHCI controller(s) that share a PCI slot with this
 * UHCI/OHCI companion first (they route the ports; as Linux's ehci-before-
 * companions rule). Called by the companion drivers' probe. */
void    ehci_before_companion(pci_dev_t *companion);
/* polling interval in frames (1, 2, 4 .. max) of an interrupt endpoint of a
 * low/full-speed device (bInterval in ms) or high-speed (2^(bInterval-1) microframes; < 8 -> 1) */
int     usb_intr_frames(usb_ep *ep, int max);

/* ---- usb.c: for class drivers ---- */
int  usb_control(usb_dev *d, u8 type, u8 req, u16 value, u16 index, void *data, u16 len);
int  usb_get_descriptor(usb_dev *d, u8 type, u8 index, u16 lang, void *buf, u16 len);
int  usb_set_interface(usb_dev *d, u8 iface, u8 alt);
int  usb_bulk(usb_ep *ep, void *data, u32 len, u32 timeout_ms);   /* bytes transferred or < 0 */
int  usb_intr_start(usb_ep *ep, u16 len, usb_intr_cb cb, void *ctx);
int  usb_iso_open(usb_ep *ep, int packets, const usb_iso_client *c);
void usb_iso_close(usb_ep *ep);
int  usb_clear_halt(usb_ep *ep);
usb_ep   *usb_find_ep(usb_iface *i, int type, int in);
const u8 *usb_find_desc(usb_dev *d, usb_iface *i, u8 type);    /* class descriptor inside the interface */
void usb_defer(void (*fn)(void *), void *arg);       /* run fn(arg) in the USB thread (any context) */
void usb_defer_cancel(void *arg);
void usb_wake(void);
extern const usb_class usb_hid_class, usb_msc_class, usb_xpad_class, usb_uac_class;

/* small helpers */
static inline u16 le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static inline u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
/* A kevent used as a mutex; lock fails (-1) only if the calling thread is being terminated. */
static inline int  kmutex_lock(kevent_t *m) { return kevent_wait(m, KWAIT_INFINITE) == 0 ? 0 : -1; }
static inline void kmutex_unlock(kevent_t *m) { kevent_set(m); }
static inline void kmutex_init(kevent_t *m) { kevent_init(m, 0, 1); }
#endif
