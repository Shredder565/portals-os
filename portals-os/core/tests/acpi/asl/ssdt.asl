/* ssdt.asl - a second table: extends the namespace of ops.asl, and is also found by LoadTable. */
DefinitionBlock ("", "SSDT", 2, "PORTAL", "SSDTTEST", 1)
{
    External (\_SB.PCI0, DeviceObj)
    External (\INT0, IntObj)
    Scope (\_SB.PCI0)
    {
        Device (SSD0)
        {
            Name (_ADR, 0x00050000)
            Method (GETI) { Return (\INT0 + 1) }
        }
    }
    Name (\SSDV, 0x55D7)
}
