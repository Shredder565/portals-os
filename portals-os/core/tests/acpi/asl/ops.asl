/*
 * ops.asl - self-checking tests of the AML interpreter. Every method T### returns
 * Zero when it passes, or the number of the step that failed. amltest runs them all.
 */
DefinitionBlock ("", "DSDT", 2, "PORTAL", "AMLTEST ", 1)
{
    Name (INT0, 0x1234)
    Name (STR0, "Hello")
    Name (BUF0, Buffer (8) { 1, 2, 3, 4, 5, 6, 7, 8 })
    Name (PKG0, Package () { 1, "two", Buffer () { 3 }, Package () { 4, 5 } })
    Name (LDED, 0)
    Mutex (MTX0, 0)
    Event (EVT0)

    /* top-level code runs at load */
    If (CondRefOf (\_OSI)) { If (\_OSI ("Windows 2015")) { LDED = 0x15 } }
    If (\_OSI ("Linux")) { LDED = 0xBAD }

    OperationRegion (MEM0, SystemMemory, 0x10000, 0x100)
    Field (MEM0, ByteAcc, NoLock, Preserve) {
        MB0, 8, MB1, 8, MW0, 16, MD0, 32,
        Offset (0x10), BIT0, 1, BIT1, 1, NIB0, 4, , 2, ODD0, 13, ODD1, 3,
        Offset (0x20), BIG0, 128,
        Offset (0x40), MQ0, 64
    }
    Field (MEM0, DWordAcc, NoLock, WriteAsOnes) { Offset (0x50), WO1, 4, WO2, 4 }
    Field (MEM0, WordAcc, NoLock, WriteAsZeros) { Offset (0x54), WZ1, 4, WZ2, 4 }
    OperationRegion (IO0, SystemIO, 0x70, 2)
    Field (IO0, ByteAcc, NoLock, Preserve) { IDX0, 8, DAT0, 8 }
    IndexField (IDX0, DAT0, ByteAcc, NoLock, Preserve) { Offset (0x10), CM10, 8, CM11, 8, CW12, 16 }
    OperationRegion (BNK0, SystemMemory, 0x11000, 0x10)
    Field (BNK0, ByteAcc, NoLock, Preserve) { BSEL, 8 }
    BankField (BNK0, BSEL, 3, ByteAcc, NoLock, Preserve) { Offset (4), BK3, 8 }
    BankField (BNK0, BSEL, 5, ByteAcc, NoLock, Preserve) { Offset (4), BK5, 8 }

    Scope (\_SB)
    {
        Device (PCI0)
        {
            Name (_HID, EisaId ("PNP0A08"))
            Name (_CID, EisaId ("PNP0A03"))
            Name (_BBN, 0)
            Name (INIC, 0)
            Method (_INI) { INIC++ }
            Device (LPCB)
            {
                Name (_ADR, 0x001F0000)
                OperationRegion (PCFG, PCI_Config, 0x60, 8)
                Field (PCFG, ByteAcc, NoLock, Preserve) { PRQA, 8, PRQB, 8 }
            }
            Device (BR1C)
            {
                Name (_ADR, 0x001C0002)
                Device (DEVX)
                {
                    Name (_ADR, 0x00030001)
                    OperationRegion (XCFG, PCI_Config, 0, 4)
                    Field (XCFG, WordAcc, NoLock, Preserve) { XVID, 16, XDID, 16 }
                }
            }
            Device (GONE)
            {
                Name (_HID, "TEST0001")
                Method (_STA) { Return (0) }
                Method (_INI) { \_SB.PCI0.INIC = 100 }
                Device (KID0) { Name (_ADR, 0) Method (_INI) { \_SB.PCI0.INIC = 200 } }
            }
            Device (HERE)
            {
                Name (_HID, "TEST0002")
                Name (_CID, Package () { "TESTCID1", EisaId ("PNP0C50") })
                Method (_STA) { Return (0x0F) }
                Method (_INI) { \_SB.PCI0.INIC += 10 }
                Name (_CRS, ResourceTemplate () {
                    Memory32Fixed (ReadWrite, 0xFED00000, 0x1000)
                    IO (Decode16, 0x60, 0x60, 1, 1)
                    IRQ (Level, ActiveLow, Shared) { 9 }
                    Interrupt (ResourceConsumer, Level, ActiveLow, Exclusive) { 43 }
                    I2cSerialBusV2 (0x2C, ControllerInitiated, 400000, AddressingMode7Bit, "\\_SB.PCI0.I2C1", 0, ResourceConsumer)
                    GpioInt (Level, ActiveLow, ExclusiveAndWake, PullUp, 0, "\\_SB.GPI0", 0, ResourceConsumer) { 0x55 }
                    QWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, Cacheable, ReadWrite, 0, 0x100000000, 0x1FFFFFFFF, 0, 0x100000000)
                })
                Method (_DSM, 4, Serialized) {
                    If (Arg0 == ToUUID ("3cdff6f7-4267-4555-ad05-b30a3d8938de")) {
                        If (Arg2 == 0) { Return (Buffer () { 3 }) }
                        If (Arg2 == 1) { Return (0x20) }
                    }
                    Return (Buffer () { 0 })
                }
            }
        }
    }

    Method (ADD2, 2) { Return (Arg0 + Arg1) }
    Method (FACT, 1) { If (Arg0 <= 1) { Return (1) } Return (Arg0 * FACT (Arg0 - 1)) }
    Method (SETR, 2) { Arg0 = Arg1 }                 /* writes through a reference */
    Method (NORV, 0) { Local0 = 1 }                  /* no Return */

    Method (T001) {   /* integer arithmetic */
        If (ADD2 (2, 3) != 5) { Return (1) }
        If ((7 - 9) != 0xFFFFFFFFFFFFFFFE) { Return (2) }
        If ((6 * 7) != 42) { Return (3) }
        Divide (17, 5, Local0, Local1)
        If (Local0 != 2 || Local1 != 3) { Return (4) }
        If ((17 % 5) != 2) { Return (5) }
        If ((1 << 40) != 0x10000000000) { Return (6) }
        If ((0x8000000000000000 >> 63) != 1) { Return (7) }
        If ((1 << 64) != 0) { Return (8) }
        If ((0xF0 & 0x3C) != 0x30 || (0xF0 | 0x0F) != 0xFF || (0xFF ^ 0x0F) != 0xF0) { Return (9) }
        If (~0 != Ones) { Return (10) }
        NAnd (0xFF, 0x0F, Local0) If (Local0 != 0xFFFFFFFFFFFFFFF0) { Return (11) }
        NOr (0xF0, 0x0F, Local0) If (Local0 != 0xFFFFFFFFFFFFFF00) { Return (12) }
        If (FindSetLeftBit (0x90) != 8 || FindSetRightBit (0x90) != 5 || FindSetLeftBit (0) != 0) { Return (13) }
        Local0 = 5 Local0++ Local0++ Local0--
        If (Local0 != 6) { Return (14) }
        If (FACT (10) != 3628800) { Return (15) }
        If (ToBCD (1234) != 0x1234 || FromBCD (0x9876) != 9876) { Return (16) }
        Return (0)
    }
    Method (T002) {   /* logic */
        If (!(1 && 2)) { Return (1) }
        If (0 || 0) { Return (2) }
        If (!(3 > 2) || !(2 < 3) || !(2 >= 2) || !(2 <= 2) || (2 != 2)) { Return (3) }
        If ("abc" != "abc") { Return (4) }
        If (!("abd" > "abc")) { Return (5) }
        If (Buffer () { 1, 2 } != Buffer () { 1, 2 }) { Return (6) }
        If (LEqual (0x10, "10") == 0) { Return (7) }           /* implicit string -> integer (hex) */
        Local0 = (5 == 5)
        If (Local0 != Ones) { Return (8) }
        Return (0)
    }
    Method (T003) {   /* control flow */
        Local0 = 0 Local1 = 0
        While (Local0 < 10) { Local0++ If (Local0 == 3) { Continue } If (Local0 == 8) { Break } Local1 += Local0 }
        If (Local1 != 25) { Return (1) }      /* 1+2+4+5+6+7 */
        If (Local0 == 8) { Local2 = 1 } ElseIf (Local0 == 9) { Local2 = 2 } Else { Local2 = 3 }
        If (Local2 != 1) { Return (2) }
        If (0) { Return (3) } Else { Local2 = 7 }
        If (Local2 != 7) { Return (4) }
        Local3 = 0
        Switch (ToInteger (Local0)) { Case (1) { Local3 = 1 } Case (Package () { 7, 8 }) { Local3 = 78 } Default { Local3 = 99 } }
        If (Local3 != 78) { Return (5) }
        If (NORV () != 0) { Return (6) }
        Return (0)
    }
    Method (T004) {   /* strings and buffers */
        Local0 = Concatenate ("abc", "def")
        If (Local0 != "abcdef" || SizeOf (Local0) != 6) { Return (1) }
        Local0 = Concatenate (Buffer () { 1, 2 }, Buffer () { 3 })
        If (SizeOf (Local0) != 3 || DerefOf (Local0 [2]) != 3) { Return (2) }
        Local0 = Concatenate (0x11, 0x22)
        If (ObjectType (Local0) != 3 || SizeOf (Local0) != 16 || DerefOf (Local0 [8]) != 0x22) { Return (3) }
        If (Mid ("abcdef", 2, 3) != "cde") { Return (4) }
        Local0 = Mid (Buffer () { 1, 2, 3, 4, 5 }, 1, 10)
        If (SizeOf (Local0) != 4 || DerefOf (Local0 [0]) != 2) { Return (5) }
        If (ToInteger ("0x1F") != 31 || ToInteger ("123") != 123) { Return (6) }
        If (ToInteger (Buffer () { 0x78, 0x56, 0x34, 0x12 }) != 0x12345678) { Return (7) }
        If (ToHexString (0xAB) != "00000000000000AB") { Return (8) }
        If (ToDecimalString (1234) != "1234") { Return (9) }
        If (ToString (Buffer () { 0x41, 0x42, 0x43, 0, 0x44 }) != "ABC") { Return (10) }
        If (ToString (Buffer () { 0x41, 0x42, 0x43 }, 2) != "AB") { Return (11) }
        Local0 = ToBuffer ("AB")
        If (SizeOf (Local0) != 3 || DerefOf (Local0 [1]) != 0x42) { Return (12) }
        Local0 = ToBuffer (0x0102)
        If (SizeOf (Local0) != 8 || DerefOf (Local0 [0]) != 2) { Return (13) }
        Local0 = "xyz" Local0 [1] = 0x41
        If (Local0 != "xAz") { Return (14) }
        If (Concatenate ("v=", 0x1A) != "v=000000000000001A") { Return (15) }
        If (SizeOf (STR0) != 5 || SizeOf (BUF0) != 8 || SizeOf (PKG0) != 4) { Return (16) }
        Return (0)
    }
    Method (T005) {   /* packages, Index, references */
        If (DerefOf (PKG0 [0]) != 1 || DerefOf (PKG0 [1]) != "two") { Return (1) }
        If (DerefOf (DerefOf (PKG0 [3]) [1]) != 5) { Return (2) }
        Local0 = PKG0                      /* a copy */
        Local0 [0] = 99
        If (DerefOf (PKG0 [0]) != 1 || DerefOf (Local0 [0]) != 99) { Return (3) }
        PKG0 [0] = 7
        If (DerefOf (PKG0 [0]) != 7) { Return (4) }
        PKG0 [0] = 1
        Local1 = RefOf (INT0)
        If (DerefOf (Local1) != 0x1234) { Return (5) }
        Name (TMP0, 5)
        SETR (RefOf (TMP0), 77)
        If (TMP0 != 77) { Return (6) }
        If (CondRefOf (\NOPE, Local2)) { Return (7) }
        If (!CondRefOf (\INT0, Local2)) { Return (8) }
        If (DerefOf (Local2) != 0x1234) { Return (9) }
        Local3 = Package (3) { 1, 2 }
        If (SizeOf (Local3) != 3 || ObjectType (Local3 [2]) != 0) { Return (10) }
        Local4 = 4
        Local3 = Package (Local4) { 9 }
        If (SizeOf (Local3) != 4) { Return (11) }
        Name (PKN0, Package () { INT0, \_SB.PCI0, STR0 })
        If (DerefOf (PKN0 [0]) != 0x1234 || DerefOf (PKN0 [2]) != "Hello") { Return (12) }
        If (ObjectType (PKN0 [1]) != 6) { Return (13) }
        Local5 = BUF0 [3]
        If (DerefOf (Local5) != 4) { Return (14) }
        Local5 = 0x55                      /* overwrites the Local, not the buffer */
        If (DerefOf (BUF0 [3]) != 4) { Return (15) }
        If (Match (Package () { 1, 5, 9, 13 }, MEQ, 9, MTR, 0, 0) != 2) { Return (16) }
        If (Match (Package () { 1, 5, 9, 13 }, MGT, 5, MLT, 13, 0) != 2) { Return (17) }
        If (Match (Package () { 1, 5, 9, 13 }, MEQ, 4, MTR, 0, 0) != Ones) { Return (18) }
        Return (0)
    }
    Method (T006) {   /* ObjectType, Store conversions, CopyObject */
        If (ObjectType (INT0) != 1 || ObjectType (STR0) != 2 || ObjectType (BUF0) != 3 || ObjectType (PKG0) != 4) { Return (1) }
        If (ObjectType (MB0) != 5 || ObjectType (\_SB.PCI0) != 6 || ObjectType (EVT0) != 7 || ObjectType (T001) != 8) { Return (2) }
        If (ObjectType (MTX0) != 9 || ObjectType (MEM0) != 10) { Return (3) }
        Name (NI, 5) Name (NS, "abc") Name (NB, Buffer (4) { 1, 2, 3, 4 })
        NI = "1F"                          /* string -> integer */
        If (NI != 0x1F || ObjectType (NI) != 1) { Return (4) }
        NS = 0x41                          /* integer -> string */
        If (ObjectType (NS) != 2) { Return (5) }
        NB = 0x0A0B                        /* integer -> buffer, length kept */
        If (ObjectType (NB) != 3 || SizeOf (NB) != 4 || DerefOf (NB [0]) != 0x0B || DerefOf (NB [1]) != 0x0A || DerefOf (NB [2]) != 0) { Return (6) }
        CopyObject ("now a string", NI)
        If (ObjectType (NI) != 2) { Return (7) }
        Local0 = 5 Local0 = "str"
        If (ObjectType (Local0) != 2) { Return (8) }
        If (ObjectType (Local7) != 0) { Return (9) }
        Return (0)
    }
    Method (T007) {   /* buffer fields */
        Name (B, Buffer (16) { })
        CreateByteField (B, 0, BY0) CreateWordField (B, 1, WD1) CreateDWordField (B, 4, DW4) CreateQWordField (B, 8, QW8)
        CreateBitField (B, 28, BT28) CreateField (B, 24, 4, F244)
        BY0 = 0x12 WD1 = 0x3456 DW4 = 0x89ABCDEF QW8 = 0x1122334455667788
        If (DerefOf (B [0]) != 0x12 || DerefOf (B [1]) != 0x56 || DerefOf (B [2]) != 0x34) { Return (1) }
        If (DW4 != 0x89ABCDEF || QW8 != 0x1122334455667788 || DerefOf (B [15]) != 0x11) { Return (2) }
        BT28 = 1 F244 = 0xA
        If (DerefOf (B [3]) != 0x1A) { Return (3) }
        CreateField (B, 0, 96, WIDE)
        If (ObjectType (WIDE) != 14) { Return (4) }
        Local0 = WIDE
        If (ObjectType (Local0) != 3 || SizeOf (Local0) != 12) { Return (5) }
        B = Buffer () { 0xFF, 0xEE }      /* in place: the fields still see it */
        If (BY0 != 0xFF || SizeOf (B) != 16 || DW4 != 0) { Return (6) }
        Return (0)
    }
    Method (T008) {   /* SystemMemory fields: widths, bit fields, update rules */
        MB0 = 0x11 MB1 = 0x22 MW0 = 0x4433 MD0 = 0x88776655
        If (MB0 != 0x11 || MW0 != 0x4433 || MD0 != 0x88776655) { Return (1) }
        OperationRegion (ALL, SystemMemory, 0x10000, 8)
        Field (ALL, QWordAcc, NoLock, Preserve) { Q, 64 }
        If (Q != 0x8877665544332211) { Return (2) }
        NIB0 = 0xF BIT0 = 1 BIT1 = 0 ODD0 = 0x1ABC ODD1 = 5
        If (BIT0 != 1 || BIT1 != 0 || NIB0 != 0xF || ODD0 != 0x1ABC || ODD1 != 5) { Return (3) }
        NIB0 = 0
        If (BIT0 != 1 || ODD0 != 0x1ABC || ODD1 != 5) { Return (4) }
        BIG0 = Buffer (16) { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }
        Local0 = BIG0
        If (ObjectType (Local0) != 3 || SizeOf (Local0) != 16 || DerefOf (Local0 [15]) != 16) { Return (5) }
        MQ0 = 0x0102030405060708
        If (MQ0 != 0x0102030405060708) { Return (6) }
        OperationRegion (RUL, SystemMemory, 0x10050, 8)
        Field (RUL, DWordAcc, NoLock, Preserve) { RD0, 32, RD1, 32 }
        RD0 = 0 RD1 = 0xFFFFFFFF
        WO1 = 0x5
        If (RD0 != 0xFFFFFFF5) { Return (7) }               /* WriteAsOnes */
        WZ2 = 0xA
        If ((RD1 & 0xFFFF) != 0x00A0) { Return (8) }        /* WriteAsZeros */
        Return (0)
    }
    Method (T009) {   /* IndexField (CMOS-like), BankField, PCI_Config */
        CM10 = 0xAB CM11 = 0xCD
        If (CM10 != 0xAB || CM11 != 0xCD) { Return (1) }
        CW12 = 0xBEEF
        If (CW12 != 0xBEEF) { Return (2) }
        BK3 = 0x33
        If (BSEL != 3) { Return (3) }
        BK5 = 0x55
        If (BSEL != 5 || BK5 != 0x55) { Return (4) }
        \_SB.PCI0.LPCB.PRQA = 0x0A \_SB.PCI0.LPCB.PRQB = 0x0B
        If (\_SB.PCI0.LPCB.PRQA != 0x0A) { Return (5) }
        If (\_SB.PCI0.BR1C.DEVX.XVID != 0x8086 || \_SB.PCI0.BR1C.DEVX.XDID != 0x1234) { Return (6) }   /* behind a bridge: bus 2 */
        Return (0)
    }
    Method (T010) {   /* mutex, event, timer, sleep */
        If (Acquire (MTX0, 0xFFFF)) { Return (1) }
        Release (MTX0)
        If (Wait (EVT0, 1) == 0) { Return (2) }
        Signal (EVT0)
        If (Wait (EVT0, 1) != 0) { Return (3) }
        Local0 = Timer
        Sleep (20) Stall (50)
        If (Timer - Local0 < 200000) { Return (4) }
        Return (0)
    }
    Method (T011) {   /* dynamic objects in methods, aliases, scopes */
        Name (DYN0, 1)
        OperationRegion (DR, SystemMemory, 0x10000 + 0x80, 4)
        Field (DR, DWordAcc, NoLock, Preserve) { DF, 32 }
        DF = 0xCAFEF00D
        If (DF != 0xCAFEF00D) { Return (1) }
        Alias (INT0, ALI0)
        If (ALI0 != 0x1234) { Return (2) }
        If (\_SB.PCI0.HERE._STA () != 0x0F) { Return (3) }
        If (\_SB.PCI0.INIC != 11) { Return (4) }            /* _INI ran for PCI0 and HERE only */
        If (LDED != 0x15) { Return (5) }
        If (\_REV != 2 || \_OS != "Microsoft Windows NT") { Return (6) }
        Return (0)
    }
    Method (T012) {   /* called twice: names made by a method go away when it returns */
        Name (ONCE, 1)
        Return (0)
    }
    Method (T013) { Return (T012 ()) }
    Method (T014) {   /* ConcatenateResTemplate, resources */
        Local0 = ConcatenateResTemplate (ResourceTemplate () { IO (Decode16, 0x60, 0x60, 1, 1) },
                                         ResourceTemplate () { IRQNoFlags () { 1 } })
        If (SizeOf (Local0) != 13) { Return (1) }
        If (DerefOf (Local0 [11]) != 0x79) { Return (2) }
        Return (0)
    }
    Method (T015) {   /* arguments: values, packages shared, Arg written locally */
        Name (P, Package () { 1, 2 })
        MODP (P)
        If (DerefOf (P [0]) != 42) { Return (1) }
        Local0 = 5
        NOCH (Local0)
        If (Local0 != 5) { Return (2) }
        If (SEVN (1, 2, 3, 4, 5, 6, 7) != 28) { Return (3) }
        Return (0)
    }
    Method (MODP, 1) { Arg0 [0] = 42 }
    Method (NOCH, 1) { Arg0 = 9 }
    Method (SEVN, 7) { Return (Arg0 + Arg1 + Arg2 + Arg3 + Arg4 + Arg5 + Arg6) }
    Method (T016) {   /* Notify reaches the host; Debug does not fail */
        Notify (\_SB.PCI0.HERE, 0x80)
        Debug = "debug text"
        Debug = 0x1234
        Return (0)
    }
    Method (T017) {   /* 64-bit corner cases */
        If ((0xFFFFFFFFFFFFFFFF + 1) != 0) { Return (1) }
        If ((0xFFFFFFFF + 1) != 0x100000000) { Return (2) }
        If (ToHexString (Ones) != "FFFFFFFFFFFFFFFF") { Return (3) }
        Return (0)
    }

    External (\DYNV, IntObj)
    External (\DYNM, MethodObj)
    External (\SSDV, IntObj)
    External (\_SB.PCI0.SSD0.GETI, MethodObj)
    Method (T018) {   /* LoadTable, Load from a memory region */
        If (CondRefOf (\DYNV)) { Return (1) }
        Local0 = LoadTable ("OEM1", "PORTAL", "DYNTABLE", "\\", "", 0)
        If (!CondRefOf (\DYNV)) { Return (2) }
        If (\DYNV != 0xD1 || \DYNM () != 0xD2) { Return (3) }
        If (\SSDV != 0x55D7 || \_SB.PCI0.SSD0.GETI () != 0x1235) { Return (4) }
        Return (0)
    }
    Method (T019) {   /* global lock: a Lock field and \_GL */
        OperationRegion (GLR, SystemMemory, 0x10090, 4)
        Field (GLR, ByteAcc, Lock, Preserve) { GLF, 8 }
        GLF = 0x5A
        Acquire (\_GL, 0xFFFF)
        Local0 = GLF
        Release (\_GL)
        If (Local0 != 0x5A) { Return (1) }
        Return (0)
    }

    /* error handling: these must fail cleanly (amltest expects an error, and the interpreter to go on) */
    Method (E001) { Local0 = 0 Return (1 / Local0) }
    Method (E002) { Local0 = 0 While (1) { Local0++ } Return (0) }
    Method (E003) { Return (DerefOf (PKG0 [9])) }
    Method (E004) { Local0 = "\\NOPE" Return (DerefOf (Local0)) }
    Method (E005) { Return (E005 ()) }
}
