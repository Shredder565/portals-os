/* intel_gt.h - registers and commands of the Gen9 render engine (intel_gt.c); offsets from the SKL PRM vol. 2c and 3. */
#ifndef PORTALS_INTEL_GT_H
#define PORTALS_INTEL_GT_H

#define GT_HANG_MS   2500          /* a batch that takes longer is a hang */
#define GT_MAX_HANGS 4

/* forcewake (masked: bit 0 = the kernel's request) */
#define FW_RENDER        0xA278u
#define FW_RENDER_ACK    0x0D84u
#define FW_BLITTER       0xA188u
#define FW_BLITTER_ACK   0x130044u
/* the render ring: base 0x2000 */
#define RING_TAIL        0x2030u
#define RING_HEAD        0x2034u
#define RING_START       0x2038u
#define RING_CTL         0x203Cu
#define RING_ACTHD_UDW   0x205Cu
#define RING_IPEIR       0x2064u
#define RING_IPEHR       0x2068u
#define RING_INSTDONE    0x206Cu
#define RING_ACTHD       0x2074u
#define RING_HWS_PGA     0x2080u
#define RING_HWSTAM      0x2098u
#define RING_MI_MODE     0x209Cu
#define   MI_MODE_STOP   (1u << 8)
#define   MI_MODE_IDLE   (1u << 9)
#define RING_IMR         0x20A8u
#define RING_EIR         0x20B0u
#define RING_RESET_CTL   0x20D0u
#define RING_ELSP        0x2230u
#define RING_EXECLIST_LO 0x2234u
#define RING_CTX_CONTROL 0x2244u
#define   CTX_INHIBIT_SYNC (1u << 3)
#define   CTX_RESTORE_INHIBIT 1u
#define RING_MODE        0x229Cu
#define   RING_MODE_EXECLISTS (1u << 15)
#define RING_CSB_LO(i)   (0x2370u + (i) * 8u)
#define   CSB_ACTIVE_IDLE (1u << 3)
#define   CSB_COMPLETE   (1u << 4)
#define RING_CSB_PTR     0x23A0u   /* 2:0 write pointer, 10:8 read pointer (masked) */
/* GT interrupts, bank 0: bits 15:0 render engine */
#define GT_IMR(n)        (0x44304u + (n) * 0x10u)
#define GT_IIR(n)        (0x44308u + (n) * 0x10u)
#define GT_IER(n)        (0x4430Cu + (n) * 0x10u)
#define   GT_IRQ_USER    (1u << 0)
#define   GT_IRQ_CSB     (1u << 8)
/* reset, faults, memory attributes, workarounds */
#define GEN6_GDRST       0x941Cu
#define   GRDOM_RENDER   (1u << 1)
#define GEN8_FAULT       0x4094u
#define GEN8_FAULT_DATA0 0x4B10u
#define GEN8_FAULT_DATA1 0x4B14u
#define GEN8_PAT_LO      0x40E0u
#define GEN8_PAT_HI      0x40E4u
#define GEN9_MOCS(i)     (0xC800u + (i) * 4u)
#define GEN9_L3_MOCS(i)  (0xB020u + (i) * 4u)
#define GEN9_GAMT_ECO    0x4AB0u
#define GAM_ECOCHK       0x4090u
#define L3SQCREG4        0xB118u

/* page table entries: present | writable, attribute index 0 */
#define PPGTT_RW         3ull

/* dwords of the ring state page of a context image */
#define CTX_CONTROL      0x03
#define CTX_RING_HEAD    0x05
#define CTX_RING_TAIL    0x07
#define CTX_RING_START   0x09
#define CTX_RING_CTL     0x0B
#define CTX_BB_STATE     0x11
#define CTX_PML4_HI      0x31
#define CTX_PML4_LO      0x33

/* commands */
#define MI_NOOP               0u
#define MI_USER_INTERRUPT     (2u << 23)
#define MI_BATCH_BUFFER_END   (10u << 23)
#define MI_LRI(n)             (0x22u << 23 | (2u * (u32)(n) - 1u))
#define MI_LRI_FORCE_POSTED   (1u << 12)
#define MI_BATCH_BUFFER_START (0x31u << 23 | 1u)
#define   MI_BB_PPGTT         (1u << 8)          /* addresses through the PPGTT; the batch is non-privileged */
#define PC_DEPTH_FLUSH   (1u << 0)
#define PC_STATE_INV     (1u << 2)
#define PC_CONST_INV     (1u << 3)
#define PC_VF_INV        (1u << 4)
#define PC_DC_FLUSH      (1u << 5)
#define PC_FLUSH_ENABLE  (1u << 7)
#define PC_TEX_INV       (1u << 10)
#define PC_INSTR_INV     (1u << 11)
#define PC_RT_FLUSH      (1u << 12)
#define PC_QW_WRITE      (1u << 14)
#define PC_TLB_INV       (1u << 18)
#define PC_CS_STALL      (1u << 20)
#define PC_GGTT          (1u << 24)
#endif
