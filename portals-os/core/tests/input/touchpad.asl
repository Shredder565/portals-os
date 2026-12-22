/*
 * touchpad.asl - how a laptop describes its I2C touchpad (for inputtest.c):
 * an LPSS I2C controller as a PCI function with the timing methods, a
 * second controller enumerated by ACPI only, a precision touchpad
 * (PNP0C50 by _CID) on the first with a GpioInt, and a second HID device
 * with an APIC Interrupt on the other.
 */
DefinitionBlock ("", "DSDT", 2, "PORTAL", "TOUCHPAD", 0x00000001)
{
    Scope (_SB)
    {
        Device (GPI0)
        {
            Name (_HID, "INT344B")
            Name (_UID, Zero)
        }
        Device (PCI0)
        {
            Name (_HID, EisaId ("PNP0A08"))
            Name (_CID, EisaId ("PNP0A03"))
            Name (_BBN, Zero)
            Device (I2C1)                       /* 00:15.1 */
            {
                Name (_ADR, 0x00150001)
                Method (SSCN, 0, NotSerialized) { Return (Package (0x03) { 0x0210, 0x0280, 0x1E }) }
                Method (FMCN, 0, NotSerialized) { Return (Package (0x03) { 0x65, 0xD2, 0x1E }) }
                Device (TPD0)
                {
                    Name (_HID, "ELAN0651")
                    Name (_CID, "PNP0C50")
                    Name (_UID, One)
                    Name (_STA, 0x0F)
                    Method (_CRS, 0, Serialized)
                    {
                        Name (SBFB, ResourceTemplate ()
                        {
                            I2cSerialBusV2 (0x0015, ControllerInitiated, 0x00061A80, AddressingMode7Bit, "\\_SB.PCI0.I2C1", 0x00, ResourceConsumer, , Exclusive, )
                        })
                        Name (SBFG, ResourceTemplate ()
                        {
                            GpioInt (Level, ActiveLow, ExclusiveAndWake, PullDefault, 0x0000, "\\_SB.GPI0", 0x00, ResourceConsumer, , ) { 0x003B }
                        })
                        Return (ConcatenateResTemplate (SBFB, SBFG))
                    }
                    Method (_DSM, 4, Serialized)
                    {
                        If (Arg0 == ToUUID ("3cdff6f7-4267-4555-ad05-b30a3d8938de"))
                        {
                            If (Arg2 == Zero)
                            {
                                If (Arg1 == One) { Return (Buffer (One) { 0x03 }) }
                                Return (Buffer (One) { 0x00 })
                            }
                            If (Arg2 == One) { Return (One) }
                        }
                        Return (Buffer (One) { 0x00 })
                    }
                }
                Device (GONE)                   /* an optional second pad that is not fitted */
                {
                    Name (_HID, "SYNA2B31")
                    Name (_CID, "PNP0C50")
                    Name (_STA, Zero)
                }
            }
        }
        Device (I2C2)                           /* ACPI-enumerated controller */
        {
            Name (_HID, "INT3433")
            Name (_UID, 0x02)
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFE105000, 0x00001000, )
                Interrupt (ResourceConsumer, Level, ActiveLow, Shared, , , ) { 0x00000007 }
            })
            Device (TPL1)
            {
                Name (_HID, "PNP0C50")
                Name (_CRS, ResourceTemplate ()
                {
                    I2cSerialBusV2 (0x002C, ControllerInitiated, 0x000186A0, AddressingMode7Bit, "^^I2C2", 0x00, ResourceConsumer, , Exclusive, )
                    Interrupt (ResourceConsumer, Level, ActiveLow, Exclusive, , , ) { 0x0000002B }
                })
                Method (_DSM, 4, Serialized)
                {
                    If (Arg0 == ToUUID ("3cdff6f7-4267-4555-ad05-b30a3d8938de") && Arg2 == One) { Return (0x20) }
                    Return (Buffer (One) { 0x00 })
                }
            }
        }
    }
}
