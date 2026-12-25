/*
 * fakebat.asl - a laptop's power devices for QEMU (tests/acpi/run.sh loads it
 * with -acpitable): a control method battery, an AC adapter, a lid and a
 * thermal zone whose state the test changes from outside while the machine
 * runs.
 *
 * The backing store is an I/O region: the 16550 UART of COM2 (ports
 * 0x2F8..0x2FF), which the test connects to a socket (-serial ... twice: COM1
 * is the Portals console). The test types a decimal number and a letter:
 *     "0A" AC offline        "1A" AC online
 *     "0L" lid closed        "1L" lid open
 *     "1S" _BST state (1 discharging, 2 charging, 4 critical)
 *     "1500R" rate (mW)      "30000C" remaining capacity (mWh)
 *     "11800V" voltage (mV)  "3232T" temperature (0.1 K)
 *     "0P" battery removed   "1P" battery inserted
 * Every method that reports state first drains the UART (POLL: While, Break,
 * Sleep, Switch - compiled to a _T_x temporary - and field I/O). In the other
 * direction \_PTS writes "PTS5\n" to the UART, so the test sees on the host
 * that Portals ran _PTS(5) before it switched the machine off.
 *
 * Events: QEMU has no embedded controller and no way to raise a GPE of our
 * own from outside, so there is no Notify(BAT0, 0x80) here. Portals polls
 * the power devices (every 2 s), and re-reads them at once on any bus check /
 * device check Notify - which QEMU does produce on demand: PCI hot-plug
 * (device_add) raises GPE 1, QEMU's own \_GPE._E01 runs and Notifies the
 * slot. That path (SCI -> GPE -> _E01 -> Notify -> refresh) is what the test
 * uses as its event.
 */
DefinitionBlock ("", "SSDT", 2, "PORTAL", "FAKEBAT", 0x00000001)
{
    Scope (\_SB)
    {
        OperationRegion (COM2, SystemIO, 0x02F8, 0x08)
        Field (COM2, ByteAcc, NoLock, Preserve)
        {
            UDAT,   8,          /* receive / transmit */
            UIER,   8,
            UIIR,   8,
            ULCR,   8,
            UMCR,   8,
            ULSR,   8,          /* bit 0: a byte is waiting; bit 5: transmitter free */
        }

        Name (VACC, Zero)       /* the number typed so far */
        Name (ACON, One)
        Name (LIDO, One)
        Name (BSTA, Zero)
        Name (BRAT, Zero)
        Name (BREM, 40000)
        Name (BVOL, 12000)
        Name (BPRS, One)
        Name (TEMP, 3182)       /* 45.0 C */
        Name (NPOL, Zero)       /* bytes received (for the test) */
        Name (FIFO, Zero)

        Method (POLL, 0, Serialized)
        {
            Local0 = Zero
            If (FIFO == Zero)
            {
                UIIR = 0xC7         /* write: FIFO control - enable and clear the 16-byte FIFOs */
                FIFO = One
            }
            While (Local0 < 64)
            {
                /* The host hands the next bytes over a moment after we took the
                 * last one: once something arrived, wait up to 0.4 s for more
                 * (QEMU fetches them in its main loop, which sleeps when nothing else
                 * happens; after the last byte this only costs the wait). */
                Local2 = Zero
                While (((ULSR & One) == Zero) && (Local0 != Zero) && (Local2 < 20))
                {
                    Sleep (0x14)
                    Local2++
                }
                If ((ULSR & One) == Zero) { Break }
                Local1 = UDAT
                Local0++
                NPOL++
                If ((Local1 >= 0x30) && (Local1 <= 0x39))
                {
                    VACC = (VACC * 10) + (Local1 - 0x30)
                }
                Else
                {
                    Switch (Local1)
                    {
                        Case (0x41) { ACON = VACC }     /* A */
                        Case (0x4C) { LIDO = VACC }     /* L */
                        Case (0x53) { BSTA = VACC }     /* S */
                        Case (0x52) { BRAT = VACC }     /* R */
                        Case (0x43) { BREM = VACC }     /* C */
                        Case (0x56) { BVOL = VACC }     /* V */
                        Case (0x54) { TEMP = VACC }     /* T */
                        Case (0x50) { BPRS = VACC }     /* P */
                    }
                    VACC = Zero
                }
            }
        }

        Method (UPUT, 1, Serialized)        /* write a string to the UART */
        {
            Local0 = SizeOf (Arg0)
            Local1 = Zero
            While (Local1 < Local0)
            {
                Local2 = Zero
                While (((ULSR & 0x20) == Zero) && (Local2 < 1000)) { Stall (10) Local2++ }
                UDAT = DerefOf (Arg0 [Local1])
                Local1++
            }
        }

        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, One)
            Name (_PCL, Package (0x01) { \_SB })
            Method (_STA, 0, NotSerialized)
            {
                POLL ()
                If (BPRS) { Return (0x1F) }
                Return (0x0F)
            }
            Name (BIXP, Package (0x15)
            {
                One,            /* revision */
                Zero,           /* power unit: mW / mWh */
                50000,          /* design capacity */
                48000,          /* last full charge capacity */
                One,            /* rechargeable */
                11400,          /* design voltage */
                4800,           /* warning */
                2400,           /* low */
                123,            /* cycle count */
                95000,          /* measurement accuracy */
                0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF,
                480, 240,       /* granularity */
                "PORTALS-BAT",  /* model */
                "00042",        /* serial */
                "LION",         /* type */
                "Portals",      /* OEM */
                Zero
            })
            Method (_BIX, 0, NotSerialized) { Return (BIXP) }
            Method (_BIF, 0, NotSerialized)
            {
                Return (Package (0x0D)
                {
                    Zero, 50000, 48000, One, 11400, 4800, 2400, 480, 240, "PORTALS-BAT", "00042", "LION", "Portals"
                })
            }
            Method (_BST, 0, NotSerialized)
            {
                POLL ()
                Local0 = Package (0x04) { Zero, Zero, Zero, Zero }
                Local0 [Zero] = BSTA
                Local0 [One] = BRAT
                Local0 [0x02] = BREM
                Local0 [0x03] = BVOL
                Return (Local0)
            }
        }

        Device (ADP1)
        {
            Name (_HID, "ACPI0003")
            Name (_UID, One)
            Name (_PCL, Package (0x01) { \_SB })
            Method (_PSR, 0, NotSerialized)
            {
                POLL ()
                Return (ACON)
            }
        }

        Device (LID0)
        {
            Name (_HID, EisaId ("PNP0C0D"))
            Method (_LID, 0, NotSerialized)
            {
                POLL ()
                Return (LIDO)
            }
        }
    }

    Scope (\_TZ)
    {
        ThermalZone (TZ00)
        {
            Method (_TMP, 0, NotSerialized)
            {
                \_SB.POLL ()
                Return (\_SB.TEMP)
            }
            Name (_CRT, 3732)       /* 100 C: Portals shuts down */
            Name (_PSV, 3632)       /*  90 C */
            Name (_TZP, 50)
        }
    }

    Method (\_PTS, 1, NotSerialized)
    {
        \_SB.UPUT (Concatenate ("PTS", ToDecimalString (Arg0)))
        \_SB.UPUT ("\n")
    }
}
