# Intel Wi-Fi driver (`core/drivers/net/wifi/iwl`)

**UNTESTED ON HARDWARE. Status in one sentence: written and tested end to end against a
simulated card, never run on a real one.** Expect the first real start to stop somewhere;
the driver is built to say exactly where (see "Trying it on a real PC").

What differs from the plan for this milestone, plainly:

- **7260 / 8265 / 9260: PCI IDs recognised and named in the boot log, not driven** (below).
- **MSI or INTx plus a 10 ms poll, not MSI-X.** The cards do both; MSI needs one cause
  register instead of the MSI-X cause tables, and the poll means a broken interrupt cannot
  stall the driver. MSI-X (and with it more than one RX queue) is future work.
- **Software CCMP, not the firmware's hardware crypto.** `ADD_STA_KEY` is not sent; frames
  go to the firmware already encrypted. The offload hook (`wifi_ops.set_key`) exists and
  the stack handles both "device decrypted" forms; the driver does not use it yet.
- **Rate scaling is the firmware's** (TLC config), as planned. **No block ack sessions**:
  the stack has the reordering buffer, this driver does not offer `ampdu_rx` yet, so the
  access point's ADDBA requests are declined and it sends single frames (slower, simpler).
- NVM: read with `NVM_GET_INFO` (what this card generation uses), not section by section.

## Cards

| card | PCI id (8086:) | firmware file (`NN` = 59..77, highest found) | transport |
| --- | --- | --- | --- |
| Wi-Fi 6 AX200 | 2723 | `iwlwifi-cc-a0-NN.ucode` | gen2 |
| Wi-Fi 6 AX201 (CNVi) | 02F0, 06F0, A0F0, 43F0 | `iwlwifi-QuZ-a0-hr-b0-NN.ucode`, else `iwlwifi-Qu-c0-hr-b0-NN.ucode` | gen2 |
| | 34F0, 4DF0 | `iwlwifi-Qu-c0-hr-b0-NN.ucode`, else `Qu-b0` / `QuZ` | gen2 |
| Wi-Fi 6E AX210 | 2725 | `iwlwifi-ty-a0-gf-a0-NN.ucode` + `iwlwifi-ty-a0-gf-a0.pnvm` | gen3 |
| Wi-Fi 6E AX211 (CNVi) | 51F0, 51F1, 54F0, 7A70, 7AF0 | `iwlwifi-so-a0-gf-a0-NN.ucode` + `iwlwifi-so-a0-gf-a0.pnvm` | gen3 |

**Not supported: 7260 / 7265 / 3165 / 3168 / 8260 / 8265 / 9260 / 9560.** They were part of
the plan but are not written: they need the first-generation transport (128-byte TFDs,
firmware sections pushed through the FH service channel, the scheduler's byte-count
tables, the legacy RX ring for 7000/8000), the two-stage start (INIT image, calibration
results in a "PHY DB", then the runtime image), NVM section reads, driver-side rate tables
(LQ command) and older versions of most commands. The 802.11 stack, the service code,
`iwl_fw.c` and the command/notification plumbing are reusable; `iwl_trans.c` and most of
`iwl_mvm.c` need a sibling. The probe prints a line naming such a card so it is not
mistaken for a failure.

## Firmware: not shipped

The driver loads Intel's firmware from `C:\PORTALS\FIRMWARE\` (`C:\PORTALS\SYSTEM\FIRMWARE\`
is accepted too). **No firmware file is in this repository or in the images: you supply
it.** Where to get it: the linux-firmware collection
(`https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git`, files
`iwlwifi-*.ucode` / `.pnvm`), or `/lib/firmware/` of any Linux installation (there the
files may be compressed: `iwlwifi-cc-a0-77.ucode.zst` -> `zstd -d`, `.xz` -> `xz -d`; the
driver wants the plain file). The licence is Intel's, in the same collection as
`LICENCE.iwlwifi_firmware`: redistribution of the unmodified binary is allowed with the
licence text and without reverse engineering; read it before you pass files on - it is the
reason we do not put them into our images without a decision by a person. Each `.ucode` is
about 1.3-1.7 MB, a `.pnvm` about 55 KB.

**Check a file before you try it**: `tests/net/wifi/run.sh` builds `fwinfo` (in its work
folder, `/tmp/wifi-test/fwinfo`); `fwinfo iwlwifi-cc-a0-77.ucode` runs the driver's loader
on the file and says whether the driver has every command version the file announces.

### What real firmware files told us

For this the loader was run once on real files (Ubuntu's `linux-firmware` package of March
2024, fetched for the test and deleted again; nothing of it is in the tree):
`iwlwifi-cc-a0-{72,73,74,77}`, `QuZ-a0-hr-b0-{72,73,74,77}`, `ty-a0-gf-a0-{72..79}`,
`so-a0-gf-a0-{72..79}`, `ty-a0-gf-a0.pnvm`, and for the format only `7260-17`, `8265-36`,
`9260-th-b0-jf-b0-46`.

- All 23 `.ucode` files parse (records, sections, separators, capabilities, command version
  table), and all 4 SKU blocks of the `.pnvm` are found - **the two file parsers are the
  only parts of this driver validated against something real.**
- **It found a real bug**: every one of these files announces **scan request version 15**;
  the driver knew 14 and 17 and would have refused to scan. It now takes 14 to 17 (15 and
  16 with the version-14 bytes, 17 with the band in the channel flags) - from our
  understanding that these versions share the layout for what we use, not from a card.
- What the files announce and the driver assumes (cc-a0-77 / QuZ-77; ty/so-79 the same
  except TX command 10): PHY context 4 (driver: 3, 4), TLC config 4 (3, 4), queue config 3
  (3, or the older command when not listed), RLC config 2, session protection 1, ADD_STA
  12, MAC context 5, binding 2, TX command 9 with TX result notification 7 (-> the newer
  `rate_n_flags` format), scan config 5, NVM_GET_INFO response 4, SoC config 2, power table
  6, BT config 6, beacon filter 4, PHY configuration 3. The driver sends one layout for
  each of the commands it does not look up; **whether those layouts are the listed
  versions was checked by structure size against a reference (below), not by a card.**
- The header's numeric version field is 0 in these files (the version is in a record and in
  the readable string), so the driver identifies a file by its name and string.

## Where the knowledge comes from

- The transport ideas and most constants: general knowledge of how these cards work.
- **Structure layouts and register numbers were cross-checked against OpenBSD's
  `if_iwxreg.h`** (Intel's interface definitions under their BSD licence), including by
  compiling that header and comparing `sizeof` of every command we send
  (`_Static_assert`s in `iwl_trans.c` / `iwl_mvm.c` hold the results). The **order of the
  start-up and association commands** was checked against OpenBSD's ISC-licensed `iwx(4)`
  driver. **No Linux iwlwifi source was read or copied**; no code was copied from OpenBSD
  either - the structure, names and logic here are ours (one thread, software crypto, one
  frame queue, no mbufs, our own error reporting).
- The cross-check against the OpenBSD header was done in an earlier pass of this work and
  not repeated for the later changes (scan versions 15/16, the firmware folder).
- Nothing was verified against real hardware. Against real firmware *files*: only the two
  file parsers (above).

## What is in the driver

`iwl_fw.c` TLV firmware parser (sections with separators, capabilities, API bits, command
versions, PHY configuration, image loader, debug addresses) and the PNVM parser.
`iwl_trans.c` CSR / periphery / memory access, NIC-ready handshake, APM start, rings
(512 RX buffers of 4 KB, command queue, one frame queue with 256-byte TFDs and the
byte-count table), context info (gen2) and context info gen3 + PRPH scratch + image loader
(AX210), interrupt causes (MSI or INTx, **and polling every 10 ms regardless**, so a
broken interrupt route cannot stall it), host commands with a 2 s timeout, firmware error
dump. `iwl_mvm.c` the conversation: PNVM, `INIT_EXTENDED_CFG`, `NVM_ACCESS_COMPLETE`,
`NVM_GET_INFO` (MAC address from the CSRs, bands, channels, chains), TX antennas, BT coex,
SoC config, DQA, device power, MCC, scan config, beacon filter off; UMAC scan request
(versions 14 and 17); PHY context (versions 3, 4; ultra-high-band layout), RLC, MAC
context, binding, ADD_STA, queue for (station 0, TID 15) by `SCD_QUEUE_CFG` or
`SCD_QUEUE_CONFIG` v3, session protection, multicast filter, time quota (old firmware),
MAC power (CAM or power save), TLC (rate control config, versions 3, 4); TX command (gen2
and gen3 layouts, both `rate_n_flags` formats); RX MPDU (descriptor v1 and v3, header
padding); TX results, scan complete, missed beacons, alive, error replies. A firmware
assert is caught, dumped, and the firmware restarted (up to 5 times). `iwl_pci.c` the
kernel glue.

**Encryption is done in software** (CCMP in `net/wifi`): the driver installs no keys in
the firmware (`ADD_STA_KEY` is not sent) and marks every frame "do not encrypt". One cipher
implementation to trust, at the cost of CPU time; the offload hook (`wifi_ops.set_key`)
is there for later. **No A-MPDU** (block-ack requests are declined), **HT20 only**.

## Confidence, part by part (for real hardware)

| part | confidence | why / what could be wrong |
| --- | --- | --- |
| PCI attach, BAR, register access, NIC lock, periphery access | high | simple, long-stable interface |
| TLV firmware file parsing | high | the format is simple; unknown records are skipped |
| APM start, NIC-ready handshake | medium-high | stable sequence; CNVi cards (AX201/AX211) may need extra steps (crystal / LTR settings) that are **not** here |
| gen2 context info + firmware hand-over (AX200/AX201) | medium | layout verified by size and field list; flags and the MSI switch (`UREG_CHICK`) are from memory + reference; if wrong: no ALIVE interrupt |
| gen3 context info, PRPH scratch, image loader (AX210/AX211) | low-medium | more fields, less certainty; PNVM selection logic is the least certain piece |
| RX ring (free/used rings, status, restocking) | medium | follows the reference's simple scheme (buffers never reordered) |
| command queue, TFD format, command headers | medium-high | |
| ALIVE parsing, error table addresses | medium | three alive versions handled by length |
| init command sequence | medium | each command is small, but the firmware asserts on any length it does not expect; firmware versions other than the newest may want a different version of some command (we check the versions we know and say so) |
| NVM_GET_INFO parsing, MAC address from CSRs | medium | MAC address byte order is the classic risk (a wrong address still works, with a random one as fallback) |
| scan request v14 / v17 | medium-low | 1940 bytes of parameters; channel flags and the probe template conventions are the likely trouble |
| PHY / MAC context, binding, ADD_STA | medium | values (rates masks, QoS parameters, FIFO mapping, filter flags) are plausible defaults |
| session protection, TLC config | medium-low | without working session protection the firmware may leave the channel during authentication; a wrong TLC only costs speed |
| TX path (TX command, padding, byte count, lowest-rate selection) | medium | `rate_n_flags` encoding per firmware generation is a classic source of asserts |
| RX MPDU parsing | medium-high | |
| interrupts via MSI | medium | polling covers for it |
| power save command | low | off unless `wifi powersave on` |
| 5 GHz with location-aware regulatory (LAR) | low | we send the "ZZ" MCC and do not process the answer; if the firmware keeps 5 GHz passive, 2.4 GHz still works |

Overall expectation for a first try on an **AX200**: firmware load and ALIVE have a fair
chance; getting through all init commands on the first attempt is maybe even odds; scan,
association and data each add risk. On CNVi cards and the AX210 family, less. The useful
outcome of a first run is the log.

## What the simulator proves (and does not)

`tests/net/wifi/iwlsim.c` is a register-level model of three cards with a small "firmware" that
checks every command's group, id, length for the version its TLV file announces, and order,
verifies the firmware image and PNVM arrive intact through the context info, parses the
TFDs of commands and frames, and feeds the RX ring. The driver runs the whole suite of
`simtest.py` on it with zero protocol violations, including recovery from injected firmware
asserts. But the model was written from the same understanding as the driver: it proves
consistency and guards against regressions; **it cannot catch a fact that both got wrong.**

## Trying it on a real PC

0. Which card: `lspci -nn | grep -i net` on Linux, or Device Manager -> the adapter ->
   Details -> Hardware Ids on Windows (`PCI\VEN_8086&DEV_2723` = AX200). Best first try: an
   **AX200** (discrete M.2 card) with `iwlwifi-cc-a0-77.ucode`. Run `fwinfo` on the file.
1. Build (`./build.sh`), write `out/portals-core.img` to a USB stick, and copy the firmware
   to the stick's FAT partition as `\PORTALS\FIRMWARE\iwlwifi-...ucode` (create the folder;
   plus the `.pnvm` for AX210/AX211). Keep the PC's Ethernet unplugged or plugged - it does
   not matter. Secure Boot off (the image is not signed).
2. Boot. Connect a serial cable if the PC has a COM port (the kernel logs to COM1,
   115200 8N1); otherwise photograph the screen or use `wifi debug` afterwards.
3. Watch for the `[iwl]` lines: `PCI ..: Intel Wi-Fi 6 AX200 ...`, `firmware ...: "..."`,
   `firmware alive: ...`, `NVM: MAC ...`, `... ready`. Then `wifi scan`,
   `wifi connect <ssid> <passphrase>`, `ping <router>`.
4. **What to send back**, whatever happens:
   - every line starting with `[iwl]` or `[wifi]` from boot on;
   - the output of `wifi debug` (card, firmware version string, command versions,
     capabilities, counters, and the error tables);
   - if there is one, the whole block between `---- firmware error report` and
     `---- end of the firmware error report` (it names the last command sent - the
     usual culprit - and the firmware's error id and data words);
   - for connection problems: `wifi verbose on`, repeat, and the `[wifi]` lines
     (state changes, dropped EAPOL frames and why).
   Useful switches: `wifi ht off` (associate as 802.11a/g), `wifi powersave off` (default).
