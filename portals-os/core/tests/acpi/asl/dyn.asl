/* dyn.asl - loaded at run time with LoadTable ("OEM1") and Load (from a memory region). */
DefinitionBlock ("", "OEM1", 2, "PORTAL", "DYNTABLE", 1)
{
    Name (\DYNV, 0xD1)
    Method (\DYNM) { Return (0xD2) }
}
