/*
 * laptop.asl - a small laptop DSDT for the host test acpitest.c: an embedded
 * controller (PNP0C09, ports 0x62/0x66, GPE 0x17) whose RAM holds the power
 * state, a battery, an AC adapter, a lid, power and sleep button devices, a
 * thermal zone, GPE methods, a PCI root bridge with a _PRT (direct interrupts
 * in APIC mode, link devices in PIC mode) and a bridge without one.
 * acpitest.c simulates the EC, the PM1 and GPE registers and PCI config space.
 */
DefinitionBlock ("", "DSDT", 2, "PORTAL", "LAPTOP  ", 0x00000001)
{
    Name (PICM, Zero)
    Method (_PIC, 1, NotSerialized) { PICM = Arg0 }
    Name (_S0, Package (0x04) { Zero, Zero, Zero, Zero })
    Name (_S3, Package (0x04) { 0x05, 0x05, Zero, Zero })
    Name (_S5, Package (0x04) { 0x07, 0x07, Zero, Zero })
    Name (PTSV, 0xFF)
    Method (_PTS, 1, NotSerialized)
    {
        PTSV = Arg0
        If (\_SB.PCI0.LPCB.EC0.ECAV) { \_SB.PCI0.LPCB.EC0.PTSM = Arg0 }
    }

    Scope (_GPE)
    {
        Name (L02C, Zero)
        Name (E03C, Zero)
        Method (_L02, 0, NotSerialized)     /* level: a control method power button */
        {
            L02C++
            Notify (\_SB.PWRB, 0x80)
        }
        Method (_E03, 0, NotSerialized) { E03C++ }
    }

    Scope (_SB)
    {
        Name (INIC, Zero)
        Method (_INI, 0, NotSerialized) { INIC++ }

        Device (PCI0)
        {
            Name (_HID, EisaId ("PNP0A08"))
            Name (_CID, EisaId ("PNP0A03"))
            Name (_ADR, Zero)
            Name (_BBN, Zero)
            Method (_PRT, 0, NotSerialized)
            {
                If (PICM)
                {
                    Return (Package (0x03)
                    {
                        Package (0x04) { 0x0002FFFF, Zero, Zero, 0x10 },
                        Package (0x04) { 0x0003FFFF, Zero, Zero, 0x11 },
                        Package (0x04) { 0x001CFFFF, 0x02, Zero, 0x12 }
                    })
                }
                Return (Package (0x03)
                {
                    Package (0x04) { 0x0002FFFF, Zero, LNKA, Zero },
                    Package (0x04) { 0x0003FFFF, Zero, LNKB, Zero },
                    Package (0x04) { 0x001CFFFF, 0x02, LNKA, Zero }
                })
            }

            Device (RP01)                   /* 00:1c.0, a bridge to bus 2 without its own _PRT */
            {
                Name (_ADR, 0x001C0000)
                Device (WLAN) { Name (_ADR, 0x00010000) }
            }

            Device (LPCB)
            {
                Name (_ADR, 0x001F0000)
                OperationRegion (PIRQ, PCI_Config, 0x60, 0x04)
                Field (PIRQ, ByteAcc, NoLock, Preserve) { PRQA, 8, PRQB, 8 }

                Device (EC0)
                {
                    Name (_HID, EisaId ("PNP0C09"))
                    Name (_UID, One)
                    Name (_GPE, 0x17)
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0062, 0x0062, 0x00, 0x01)
                        IO (Decode16, 0x0066, 0x0066, 0x00, 0x01)
                    })
                    Name (ECAV, Zero)
                    Method (_REG, 2, NotSerialized)
                    {
                        If (Arg0 == 0x03) { ECAV = Arg1 }
                    }
                    OperationRegion (ERAM, EmbeddedControl, Zero, 0x100)
                    Field (ERAM, ByteAcc, Lock, Preserve)
                    {
                        ACON,   1,
                        LIDO,   1,
                        BPRS,   1,
                        Offset (0x01),
                        BSTA,   8,
                        BRAT,   16,
                        BREM,   16,
                        BVOL,   16,
                        BFUL,   16,
                        TEMP,   16,
                        Offset (0x10),
                        PTSM,   8,
                        QCNT,   8
                    }
                    Method (_Q20, 0, NotSerialized) { QCNT++ Notify (\_SB.BAT0, 0x80) }
                    Method (_Q21, 0, NotSerialized) { QCNT++ Notify (\_SB.ADP1, 0x80) }
                    Method (_Q22, 0, NotSerialized) { QCNT++ Notify (\_SB.LID0, 0x80) }
                    Method (_Q23, 0, NotSerialized) { QCNT++ Notify (\_TZ.THM0, 0x80) }
                    Method (_Q24, 0, NotSerialized) { QCNT++ Notify (\_SB.BAT0, 0x81) }
                }
            }
        }

        Device (LNKA)
        {
            Name (_HID, EisaId ("PNP0C0F"))
            Name (_UID, One)
            Method (_CRS, 0, Serialized)
            {
                Name (RBUF, ResourceTemplate () { IRQ (Level, ActiveLow, Shared, _Y00) {} })
                CreateWordField (RBUF, \_SB.LNKA._CRS._Y00._INT, IRQW)
                IRQW = One << (\_SB.PCI0.LPCB.PRQA & 0x0F)
                Return (RBUF)
            }
        }
        Device (LNKB)
        {
            Name (_HID, EisaId ("PNP0C0F"))
            Name (_UID, 0x02)
            Method (_CRS, 0, Serialized)
            {
                Local0 = ResourceTemplate () { Interrupt (ResourceConsumer, Level, ActiveHigh, Shared) { 0 } }
                CreateDWordField (Local0, 0x05, IRQD)
                IRQD = \_SB.PCI0.LPCB.PRQB
                Return (Local0)
            }
        }

        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, One)
            Method (_STA, 0, NotSerialized)
            {
                If (\_SB.PCI0.LPCB.EC0.ECAV && \_SB.PCI0.LPCB.EC0.BPRS) { Return (0x1F) }
                Return (0x0F)
            }
            Method (_BIF, 0, NotSerialized)
            {
                Local0 = Package (0x0D) { One, 5200, 5000, One, 11100, 500, 250, 10, 10, "LAPTOP-BAT ", "1234", "LiP", "Portals" }
                Local0 [0x02] = \_SB.PCI0.LPCB.EC0.BFUL
                Return (Local0)
            }
            Method (_BST, 0, NotSerialized)
            {
                Local0 = Package (0x04) { Zero, Zero, Zero, Zero }
                Local0 [Zero] = \_SB.PCI0.LPCB.EC0.BSTA
                Local0 [One] = \_SB.PCI0.LPCB.EC0.BRAT
                Local0 [0x02] = \_SB.PCI0.LPCB.EC0.BREM
                Local0 [0x03] = \_SB.PCI0.LPCB.EC0.BVOL
                Return (Local0)
            }
        }
        Device (ADP1)
        {
            Name (_HID, "ACPI0003")
            Method (_PSR, 0, NotSerialized) { Return (\_SB.PCI0.LPCB.EC0.ACON) }
        }
        Device (LID0)
        {
            Name (_HID, EisaId ("PNP0C0D"))
            Method (_LID, 0, NotSerialized) { Return (\_SB.PCI0.LPCB.EC0.LIDO) }
        }
        Device (PWRB) { Name (_HID, EisaId ("PNP0C0C")) }
        Device (SLPB) { Name (_HID, EisaId ("PNP0C0E")) }
        Device (GONE)                       /* not present: must not be counted */
        {
            Name (_HID, EisaId ("PNP0C0D"))
            Name (_STA, Zero)
        }
    }

    Scope (_TZ)
    {
        ThermalZone (THM0)
        {
            Method (_TMP, 0, NotSerialized) { Return (\_SB.PCI0.LPCB.EC0.TEMP) }
            Method (_CRT, 0, NotSerialized) { Return (3782) }
            Name (_PSV, 3632)
        }
    }
}
