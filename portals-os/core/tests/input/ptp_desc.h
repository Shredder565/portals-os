/*
 * ptp_desc.h - the sample report descriptor Microsoft publishes for Windows
 * Precision Touchpads ("Touchpad sample report descriptors" in the Windows
 * hardware documentation; the same one is in the HID over I2C sample
 * firmware): a touch pad collection with five finger collections
 * (confidence, tip switch, contact ID, X, Y with the physical size 4.00 x
 * 2.75 inches), scan time, contact count, button 1, the feature reports
 * "contact count maximum / pad type" and the PTPHQA certification blob; a
 * configuration collection with the Input Mode and the surface/button
 * switch features; and a mouse collection for hosts that do not know
 * precision touchpads. Transcribed by hand from the documentation (this
 * build machine could not download it to compare byte by byte); the report
 * IDs, which the sample leaves as REPORTID_* macros, are ours.
 */
#define REPORTID_TOUCHPAD        0x01
#define REPORTID_MAX_COUNT       0x02
#define REPORTID_PTPHQA          0x03
#define REPORTID_FEATURE         0x04
#define REPORTID_FUNCTION_SWITCH 0x05
#define REPORTID_MOUSE           0x06

#define PTP_FINGER \
    0x05, 0x0d,                         /*   USAGE_PAGE (Digitizers) */ \
    0x09, 0x22,                         /*   USAGE (Finger) */ \
    0xa1, 0x02,                         /*   COLLECTION (Logical) */ \
    0x15, 0x00,                         /*     LOGICAL_MINIMUM (0) */ \
    0x25, 0x01,                         /*     LOGICAL_MAXIMUM (1) */ \
    0x09, 0x47,                         /*     USAGE (Confidence) */ \
    0x09, 0x42,                         /*     USAGE (Tip switch) */ \
    0x95, 0x02,                         /*     REPORT_COUNT (2) */ \
    0x75, 0x01,                         /*     REPORT_SIZE (1) */ \
    0x81, 0x02,                         /*     INPUT (Data,Var,Abs) */ \
    0x95, 0x01,                         /*     REPORT_COUNT (1) */ \
    0x75, 0x02,                         /*     REPORT_SIZE (2) */ \
    0x25, 0x02,                         /*     LOGICAL_MAXIMUM (2) */ \
    0x09, 0x51,                         /*     USAGE (Contact Identifier) */ \
    0x81, 0x02,                         /*     INPUT (Data,Var,Abs) */ \
    0x75, 0x01,                         /*     REPORT_SIZE (1) */ \
    0x95, 0x04,                         /*     REPORT_COUNT (4) */ \
    0x81, 0x03,                         /*     INPUT (Cnst,Var,Abs) */ \
    0x05, 0x01,                         /*     USAGE_PAGE (Generic Desktop) */ \
    0x15, 0x00,                         /*     LOGICAL_MINIMUM (0) */ \
    0x26, 0xff, 0x0f,                   /*     LOGICAL_MAXIMUM (4095) */ \
    0x75, 0x10,                         /*     REPORT_SIZE (16) */ \
    0x55, 0x0e,                         /*     UNIT_EXPONENT (-2) */ \
    0x65, 0x13,                         /*     UNIT (Inch, English Linear) */ \
    0x09, 0x30,                         /*     USAGE (X) */ \
    0x35, 0x00,                         /*     PHYSICAL_MINIMUM (0) */ \
    0x46, 0x90, 0x01,                   /*     PHYSICAL_MAXIMUM (400) */ \
    0x95, 0x01,                         /*     REPORT_COUNT (1) */ \
    0x81, 0x02,                         /*     INPUT (Data,Var,Abs) */ \
    0x46, 0x13, 0x01,                   /*     PHYSICAL_MAXIMUM (275) */ \
    0x09, 0x31,                         /*     USAGE (Y) */ \
    0x81, 0x02,                         /*     INPUT (Data,Var,Abs) */ \
    0xc0                                /*   END_COLLECTION */

#define PTP_TAIL \
    0x55, 0x0C,                         /*   UNIT_EXPONENT (-4) */ \
    0x66, 0x01, 0x10,                   /*   UNIT (Seconds) */ \
    0x47, 0xff, 0xff, 0x00, 0x00,       /*   PHYSICAL_MAXIMUM (65535) */ \
    0x27, 0xff, 0xff, 0x00, 0x00,       /*   LOGICAL_MAXIMUM (65535) */ \
    0x75, 0x10,                         /*   REPORT_SIZE (16) */ \
    0x95, 0x01,                         /*   REPORT_COUNT (1) */ \
    0x05, 0x0d,                         /*   USAGE_PAGE (Digitizers) */ \
    0x09, 0x56,                         /*   USAGE (Scan Time) */ \
    0x81, 0x02,                         /*   INPUT (Data,Var,Abs) */ \
    0x09, 0x54,                         /*   USAGE (Contact count) */ \
    0x25, 0x7f,                         /*   LOGICAL_MAXIMUM (127) */ \
    0x95, 0x01,                         /*   REPORT_COUNT (1) */ \
    0x75, 0x08,                         /*   REPORT_SIZE (8) */ \
    0x81, 0x02,                         /*   INPUT (Data,Var,Abs) */ \
    0x05, 0x09,                         /*   USAGE_PAGE (Button) */ \
    0x09, 0x01,                         /*   USAGE (Button 1) */ \
    0x25, 0x01,                         /*   LOGICAL_MAXIMUM (1) */ \
    0x75, 0x01,                         /*   REPORT_SIZE (1) */ \
    0x95, 0x01,                         /*   REPORT_COUNT (1) */ \
    0x81, 0x02,                         /*   INPUT (Data,Var,Abs) */ \
    0x95, 0x07,                         /*   REPORT_COUNT (7) */ \
    0x81, 0x03,                         /*   INPUT (Cnst,Var,Abs) */ \
    0x05, 0x0d,                         /*   USAGE_PAGE (Digitizers) */ \
    0x85, REPORTID_MAX_COUNT,           /*   REPORT_ID (Feature) */ \
    0x09, 0x55,                         /*   USAGE (Contact Count Maximum) */ \
    0x09, 0x59,                         /*   USAGE (Pad Type) */ \
    0x75, 0x04,                         /*   REPORT_SIZE (4) */ \
    0x95, 0x02,                         /*   REPORT_COUNT (2) */ \
    0x25, 0x0f,                         /*   LOGICAL_MAXIMUM (15) */ \
    0xb1, 0x02,                         /*   FEATURE (Data,Var,Abs) */ \
    0x06, 0x00, 0xff,                   /*   USAGE_PAGE (Vendor Defined) */ \
    0x85, REPORTID_PTPHQA,              /*   REPORT_ID (PTPHQA) */ \
    0x09, 0xC5,                         /*   USAGE (Vendor Usage 0xC5) */ \
    0x15, 0x00,                         /*   LOGICAL_MINIMUM (0) */ \
    0x26, 0xff, 0x00,                   /*   LOGICAL_MAXIMUM (255) */ \
    0x75, 0x08,                         /*   REPORT_SIZE (8) */ \
    0x96, 0x00, 0x01,                   /*   REPORT_COUNT (256) */ \
    0xb1, 0x02,                         /*   FEATURE (Data,Var,Abs) */ \
    0xc0,                               /* END_COLLECTION */ \
    /* configuration collection */ \
    0x05, 0x0d,                         /* USAGE_PAGE (Digitizers) */ \
    0x09, 0x0E,                         /* USAGE (Configuration) */ \
    0xa1, 0x01,                         /* COLLECTION (Application) */ \
    0x85, REPORTID_FEATURE,             /*   REPORT_ID (Feature) */ \
    0x09, 0x22,                         /*   USAGE (Finger) */ \
    0xa1, 0x02,                         /*   COLLECTION (Logical) */ \
    0x09, 0x52,                         /*     USAGE (Input Mode) */ \
    0x15, 0x00,                         /*     LOGICAL_MINIMUM (0) */ \
    0x25, 0x0a,                         /*     LOGICAL_MAXIMUM (10) */ \
    0x75, 0x08,                         /*     REPORT_SIZE (8) */ \
    0x95, 0x01,                         /*     REPORT_COUNT (1) */ \
    0xb1, 0x02,                         /*     FEATURE (Data,Var,Abs) */ \
    0xc0,                               /*   END_COLLECTION */ \
    0x09, 0x22,                         /*   USAGE (Finger) */ \
    0xa1, 0x00,                         /*   COLLECTION (Physical) */ \
    0x85, REPORTID_FUNCTION_SWITCH,     /*     REPORT_ID (Feature) */ \
    0x09, 0x57,                         /*     USAGE (Surface switch) */ \
    0x09, 0x58,                         /*     USAGE (Button switch) */ \
    0x75, 0x01,                         /*     REPORT_SIZE (1) */ \
    0x95, 0x02,                         /*     REPORT_COUNT (2) */ \
    0x25, 0x01,                         /*     LOGICAL_MAXIMUM (1) */ \
    0xb1, 0x02,                         /*     FEATURE (Data,Var,Abs) */ \
    0x95, 0x06,                         /*     REPORT_COUNT (6) */ \
    0xb1, 0x03,                         /*     FEATURE (Cnst,Var,Abs) */ \
    0xc0,                               /*   END_COLLECTION */ \
    0xc0,                               /* END_COLLECTION */ \
    /* mouse collection */ \
    0x05, 0x01,                         /* USAGE_PAGE (Generic Desktop) */ \
    0x09, 0x02,                         /* USAGE (Mouse) */ \
    0xa1, 0x01,                         /* COLLECTION (Application) */ \
    0x85, REPORTID_MOUSE,               /*   REPORT_ID (Mouse) */ \
    0x09, 0x01,                         /*   USAGE (Pointer) */ \
    0xa1, 0x00,                         /*   COLLECTION (Physical) */ \
    0x05, 0x09,                         /*     USAGE_PAGE (Button) */ \
    0x19, 0x01,                         /*     USAGE_MINIMUM (Button 1) */ \
    0x29, 0x02,                         /*     USAGE_MAXIMUM (Button 2) */ \
    0x25, 0x01,                         /*     LOGICAL_MAXIMUM (1) */ \
    0x75, 0x01,                         /*     REPORT_SIZE (1) */ \
    0x95, 0x02,                         /*     REPORT_COUNT (2) */ \
    0x81, 0x02,                         /*     INPUT (Data,Var,Abs) */ \
    0x95, 0x06,                         /*     REPORT_COUNT (6) */ \
    0x81, 0x03,                         /*     INPUT (Cnst,Var,Abs) */ \
    0x05, 0x01,                         /*     USAGE_PAGE (Generic Desktop) */ \
    0x09, 0x30,                         /*     USAGE (X) */ \
    0x09, 0x31,                         /*     USAGE (Y) */ \
    0x75, 0x10,                         /*     REPORT_SIZE (16) */ \
    0x95, 0x02,                         /*     REPORT_COUNT (2) */ \
    0x25, 0x0a,                         /*     LOGICAL_MAXIMUM (10) */ \
    0x81, 0x06,                         /*     INPUT (Data,Var,Rel) */ \
    0xc0,                               /*   END_COLLECTION */ \
    0xc0                                /* END_COLLECTION */

#define PTP_HEAD \
    0x05, 0x0d,                         /* USAGE_PAGE (Digitizers) */ \
    0x09, 0x05,                         /* USAGE (Touch Pad) */ \
    0xa1, 0x01,                         /* COLLECTION (Application) */ \
    0x85, REPORTID_TOUCHPAD             /*   REPORT_ID (Touch pad) */

/* the sample as published: five fingers per report */
static const u8 ptp_sample_desc[] = { PTP_HEAD, PTP_FINGER, PTP_FINGER, PTP_FINGER, PTP_FINGER, PTP_FINGER, PTP_TAIL };
/* the same pad reporting two fingers per report ("hybrid mode": more contacts follow in further reports) */
static const u8 ptp_hybrid_desc[] = { PTP_HEAD, PTP_FINGER, PTP_FINGER, PTP_TAIL };
