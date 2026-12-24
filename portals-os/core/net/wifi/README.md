# Wi-Fi: the 802.11 station stack and supplicant (`core/net/wifi`)

Our own code, no hostap/wpa_supplicant/mac80211 parts. It builds into the kernel (through
the wrapper files in `drivers/net/wifi/`) and, with `-DNET_HOST`, into the host tests in
`tests/net/wifi/`. **No real Wi-Fi hardware has run this code yet** (no virtual machine has a
Wi-Fi card): what is listed as working, works against simulators - see "Tests" and
"What is tested how" at the end.

| file | what |
| --- | --- |
| `ieee80211.h` | the stack's interface, the driver interface (`wifi_ops`), all types |
| `frames.c` | information elements; beacon / probe response -> `wifi_bss` (SSID, channel, RSSI, security from the RSN and WPA elements, HT / VHT / HE capabilities); builds probe request, authentication, (re)association request, deauthentication, our RSN element; 802.11 data <-> Ethernet (LLC/SNAP, bridge-tunnel, QoS data), A-MSDU receive |
| `scan.c` | the BSS table (64 entries, ageing, hidden SSIDs resolved by probe responses); the regulatory rules (world-safe channel set) |
| `sta.c` | the station: scan -> join -> authenticate -> associate -> 4-way handshake -> connected; reconnect with back-off, roaming, beacon loss, power save, management frame protection; block ack sessions and the A-MPDU reordering buffer; `wlan0` for the TCP/IP stack (DHCP restarts on every new connection, IPv6 router solicitation again) |
| `wpa.c` | the supplicant: PBKDF2 passphrase -> PMK, 4-way and group key handshakes, PTK by PRF-SHA1 (AKM 2) or KDF-SHA256 (AKM 6, 8), MIC HMAC-SHA1-128 or AES-128-CMAC, GTK / IGTK from the AES-key-wrapped key data |
| `ccmp.c` | AES-CCM (RFC 3610), CCMP-128 framing with AAD / nonce construction for data and management frames, AES-CMAC, BIP-CMAC-128, AES key wrap / unwrap |
| `sae.c` | WPA3-Personal: SAE on P-256 (group 19), hunting-and-pecking and hash-to-element (H2E); uses the field / point code of `net/tls/ec.c` |

Hashes, HMAC, PBKDF2, HKDF, AES and P-256 come from `core/net/tls` (one small addition
there: `port.h` got a kernel build mode).

## What it does

- **Scanning**: by the device/firmware (`wifi_ops.scan`: results arrive as beacons and
  probe responses) or by the stack itself for simple devices (`set_channel` + probe
  requests, active or passive per channel).
- **Regulatory**: we know no country, so only what is legal everywhere (`scan.c`,
  applied to every device's channel list by `wifi_attach`): 2.4 GHz channels 1-11 are
  probed, 12-13 only listened on, 14 never used; 5 GHz 36-48 and 149-165 are listened on
  and probed only once an access point was heard there (in the last minute); the radar
  (DFS) channels 52-144 are listened on only, always; 6 GHz listen only; anything else is
  dropped. A device's own "passive" flags (its NVM's or firmware's idea of the law) can
  only make this stricter. We transmit on a 5 GHz channel only to an access point that is
  operating there (it is the one responsible for radar detection). Country elements in
  beacons are parsed but not used to widen anything.
- **Networks**: open; WPA2-Personal (CCMP); WPA2 with management frame protection
  (PSK-SHA256); WPA3-Personal (SAE, H2E when the AP offers it); WPA2/WPA3 transition
  (SAE preferred). Refused as unsupported, with a clear error: WEP, WPA1 / TKIP (also a
  TKIP *group* cipher), GCMP-only, **WPA2/WPA3-Enterprise (802.1X/EAP: out of scope)**, OWE.
- **Security details**: per-TID replay counters; unencrypted data dropped once keys are
  installed; the RSN element of message 3 must equal the beacon's; a repeated message 3 or
  group message never re-installs a key in use (KRACK); A-MSDUs dressed up as plain frames
  are dropped; with PMF, unprotected deauth/disassoc/action frames are ignored, broadcast
  ones need a valid BIP MMIE, SA Query is answered. A wrong passphrase is recognised (the
  AP rejects message 2 and throws us out / stays silent after an SAE confirm) and reported
  after two attempts instead of retrying forever.
- **Roaming** (same SSID): signal below -72 dBm for 3 s -> background scan -> reassociate
  with an AP at least 8 dB better; the IP address is kept. **Reconnect**: after a
  deauthentication or 8 s without beacons, with back-off 0.2 s .. 30 s.
- **Power save**: handed to the device when it can do it itself (Intel firmware),
  otherwise the basic 802.11 scheme (null frame with the PM bit, wake on the beacon's TIM).
- **A-MSDU** receive (also inside an A-MPDU); **A-MPDU receive**: an ADDBA request is
  accepted when the driver can acknowledge aggregates (`wifi_ops.ampdu_rx`; BlockAck frames
  are sent by hardware/firmware, never by us) - immediate block ack, window up to 64. Frames
  of that TID then go through a reordering buffer (holes wait up to 100 ms; a BlockAckReq
  or a jump past the window moves it; DELBA and disconnect end the session). The CCMP
  packet number is checked when a frame *leaves* the buffer, in sequence order - an old
  frame replayed under a fresh sequence number (the number is not covered by the MIC) is
  caught there. We never start a session for our own sending.
- **Rates** are the device's business (firmware rate scaling); a device without it gets
  what its driver picks - there is no rate control algorithm in the stack. We associate as
  an 802.11n (HT) station, 20 MHz, 1-2 streams. 40/80/160 MHz, VHT and HE operation are
  parsed from beacons but not negotiated yet: the next step for speed, not for function.
- **Not accepted, on purpose** (documented as insecure): WEP and WPA1/TKIP networks - also
  WPA2 networks whose *group* cipher is TKIP - are listed as "not supported" and never
  joined. There is no TKIP or WEP code in the tree.

## Not there

WPA-Enterprise; WEP/TKIP (refused, see above); **GCMP-256** (was "if cheap": it is not -
a second key length through the PTK derivation, key installation and both ciphers' framing;
networks that offer only GCMP are listed as not supported, WPA3-Personal's mandatory
cipher is CCMP-128); fragment reassembly (fragmented frames are dropped; rare); block ack
sessions for our own transmissions (TX aggregation is the firmware's job where there is
one); 802.11r/k/v fast roaming; WPS; ad-hoc / AP / monitor modes; SAE groups other than 19,
SAE-PK, password identifiers (the H2E code takes one - it is in the standard's test
vector - but profiles have no field for it); OWE; country-specific regulatory domains (only
the world-safe set above); more than one adapter.

## The driver interface (`wifi_ops`, in short)

`scan` (or `set_channel` for stack-side scanning), `join(bss)`, `set_assoc(bss, on, aid)`,
`leave`, `tx(frame, flags)` (complete 802.11 frames; must not block), `set_key` (the
**hardware crypto offload hook**: return 1 and the stack only numbers the packets; NULL or
0 = software CCMP, which is what both existing drivers use), `set_power_save`, `service`
(interrupt work: hands received frames to `wifi_rx`), `dump`, `ampdu_rx(tid, start, ssn,
window)` (NULL = block ack requests are declined). There is no start/stop pair: a driver is
started by `wifi_kernel_add_adapter`'s callback and runs until power-off. All of it is called from one
thread (the kernel's "wifi" thread), except `tx`, which the network stack also calls under
its lock.

## The kernel side (`core/drivers/net/wifi`)

- `wifi_kernel.c`: the wifi thread, saved networks, status, system calls, the shell command.
  **Saved networks**: `HKLM\SOFTWARE\Portals\Wlan\Profiles\<SSID in hex>` (SSID, Security,
  AutoConnect; readable by everyone) and the secrets in `HKLM\SAM\Wlan\<SSID in hex>`: `PMK`
  (PBKDF2 of the passphrase: what WPA2 needs) and `Password` (the passphrase: what WPA3-SAE
  needs for every connection), each **encrypted with a machine key** (AES-128-CCM, random
  nonce, bound to the profile's name; the key is derived from 32 random bytes in
  `HKLM\SAM\Wlan\MachineKey`).
  **This is obfuscation, not protection**: the machine key lies in the same hive as what it
  encrypts. What keeps other users' programs away while the system runs is that the SAM hive
  is SYSTEM-only and that no system call returns a key in the clear; against somebody who
  reads the disk there is nothing. It keeps passphrases out of registry dumps and gives
  `WlanGetProfile` something to return. To be replaced by DPAPI (a key sealed by the logon
  secret or a TPM) when Portals has one - `protect()` / `unprotect()` in `wifi_kernel.c` are
  the only places to change. A saved network in range is joined automatically (also at
  boot: the wifi thread scans as soon as the adapter is up), unless its profile says
  `connectionMode` manual or the user disconnected by hand.
  **Status** for the tray and Settings: system call `WLAN_SYS_STATUS` (`wlan_abi.h`),
  the key `HKLM\SOFTWARE\Portals\Wlan\Status` (Present, Adapter, State, StateName, SSID,
  SignalBars 0..4, Channel, Security, Error, ErrorName, ScanSeq, MacAddress; rewritten only
  when one of them changes - `RegNotifyChangeKeyValue` works on it), and for kernel
  code `int wifi_tray_status(int *state, int *signal_percent, char *ssid, int max)`
  (declare it weak, like `acpi_power_tray`). **There is no tray flyout yet**: the taskbar
  belongs to the desktop (`shell/`, `core/apps/`), which we do not edit; everything a flyout
  or a Settings page needs is in wlanapi.dll (list, connect with a passphrase, disconnect,
  forget, notifications) and in the status key above.
- Shell: `wifi scan | list | connect <ssid> [passphrase] | disconnect | status | saved |
  forget <ssid> | debug | verbose on|off | powersave on|off | ht on|off | sim`.
- `wifisim.c`: **`wifi sim`** creates a virtual adapter with three simulated access points
  (`Portals-Open`, `Portals-WPA2`, `Portals-WPA3`, passphrase `portals123`, each with DHCP
  and a pingable gateway 10.77.N.1) - the whole stack above the driver is real, so Wi-Fi
  user interfaces can be built and tested in QEMU.
- `win32/wlanapi/user/wlanapi.c`: **wlanapi.dll**: `WlanOpenHandle`, `WlanCloseHandle`,
  `WlanEnumInterfaces`, `WlanScan`, `WlanGetAvailableNetworkList`, `WlanGetNetworkBssList`,
  `WlanConnect` (saved profile by name, temporary profile XML, or SSID), `WlanDisconnect`,
  `WlanQueryInterface` (state, current connection, RSSI, channel), `WlanGetProfileList`,
  `WlanSetProfile` (SSID, passphrase and `connectionMode` from the XML are saved by the
  kernel), `WlanGetProfile` (XML; the key comes back `<protected>true</protected>` as the
  machine-key-encrypted bytes in hex, never the passphrase, also when
  `WLAN_PROFILE_GET_PLAINTEXT_KEY` is asked for), `WlanDeleteProfile`,
  `WlanRegisterNotification` (ACM notifications scan complete, connection start / complete /
  attempt fail, disconnected, from a thread that polls four times a second),
  `WlanFreeMemory`, `WlanReasonCodeToString`. A profile's name is its SSID. Not there:
  protected keys given to `WlanSetProfile`, 802.1X profiles, hosted networks, MSM
  notifications; any program may call these (no per-profile access control yet).
- `iwl/`: the Intel driver - its own README.

## Tests (`tests/net/wifi/run.sh`, part of `test.sh`'s extra tests)

All host programs are built with AddressSanitizer and UBSan.

1. `test_vectors`: PBKDF2 (IEEE 802.11 Annex J.4.2, all three), PRF (J.3.2, all three),
   AES-CCM (RFC 3610 packet vectors 1, 2, 3, 7), the CCMP MPDU vector of the standard, AES
   key wrap (RFC 3394), AES-CMAC (RFC 4493, all four), BIP, **the SAE vector of IEEE
   802.11-2020 Annex J.10** (hunting-and-pecking: our commit message byte for byte, KCK,
   PMK, PMKID; hash-to-element: PT and PWE with a password identifier), frame parsing and
   building, data frame conversions, A-MSDU cases.
2. `test_fuzz`: hostile frames - mutated beacons / elements / RSN / A-MSDU into the
   parsers, damaged EAPOL-Key frames into the supplicant (also correctly MIC'ed and
   key-wrapped ones with damaged contents: an access point that knows the passphrase),
   damaged SAE commits (and the forbidden scalars, off-curve points, reflection), and
   random management / control / correctly-encrypted-but-garbage data frames into the
   station in every state, each frame in a heap block of exactly its size. Two seeds per
   run, one of them new every time (printed, repeatable).
3. `crosscheck.py`: the C code against other implementations on random inputs - PMK against
   **wpa_supplicant's `wpa_passphrase`** (if installed) and Python's `hashlib`; PTK for AKM
   2/6/8, EAPOL MICs, CCMP both ways for every header shape, tampering, CMAC, key wrap, BIP
   against the Python `cryptography` package; SAE against a separate Python big-integer
   implementation.
4. `simtest.py` + `simap.py`: simulated access points (written for these tests; their
   cryptography is Python's) with a DHCP server and a TCP echo server behind them, against
   the station process (`sta_host`: the real stack, TCP/IP stack and a driver) in lock
   step: scan, open, WPA2 (4-way handshake, DHCP and ping through CCMP both ways, broadcast
   under the GTK, replay, damaged MIC, plaintext injection, A-MSDU, KRACK, group rekey,
   deauth -> reconnect), wrong passphrase, tampered message 3, PMF, SAE (H&P and H2E, wrong
   password), transition mode, unsupported networks, hidden SSID, roaming between two
   access points, beacon loss, power save; **a TCP transfer (100 kB echoed) over an open,
   a WPA2 and a WPA3 link on a bad radio** (2 % of the data frames lost, 3 % delayed past
   later ones, 4 % replayed, both directions; replays must be dropped and counted, the data
   must arrive intact); **block ack sessions** (reordering, holes, timeouts, BlockAckReq,
   window jumps, sequence wrap, A-MSDU in A-MPDU, replay under a new sequence number, PMF,
   DELBA, the TCP transfer again inside a session); **where probe requests are sent** by
   the stack's own scan (2.4 GHz 1-11 only; a 5 GHz channel after an access point was heard;
   never on a radar channel; channel 14 never tuned) - with the fake driver, with stack-side
   scanning, and through the Intel driver on three simulated cards (which decline block
   ack, so those two tests run with the fake driver only).
5. `fwinfo`: the Intel firmware loader on real firmware files, if `WIFI_FW_DIR` names a
   folder with some (none are shipped) - see `drivers/net/wifi/iwl/README.md`.
6. QEMU, two boots of one disk with `wifi sim` (a kernel test device: the virtual adapter
   of `drivers/net/wifi/wifisim.c`): shell commands, `wlantest.exe` (a mingw program on
   wlanapi.dll: list, connect with a temporary profile, set / get / delete profile, connect
   by profile name, notifications), registry profiles (no passphrase in the clear),
   automatic reconnection after the reboot.

## What is tested how (and what is not)

| | how |
| --- | --- |
| hashes, PBKDF2, PRF, CCM, CMAC, key wrap | published vectors + independent implementations (Python `cryptography`, `wpa_passphrase`) |
| SAE (both PWE methods, the exchange, KCK / PMK / PMKID) | the standard's own vector (J.10) + a Python model |
| 4-way / group handshake, CCMP framing, BIP, PMF rules | against an access point whose crypto is Python's - an AP written by us from the same reading of the standard; **never against hostapd or a real AP** (hostapd needs a kernel radio: mac80211_hwsim cannot be loaded in the build sandbox) |
| parsers and state machine robustness | fuzzing under ASan/UBSan (found nothing in the final code; it does find deliberately removed length checks) |
| scanning, regulatory flags, roaming, reconnect, power save, block ack | simulation only; timing on a real radio (dwell times, beacon loss, roam thresholds) is untested |
| kernel glue, registry profiles, wlanapi.dll, the `wifi` command | QEMU with the virtual adapter |
| everything below `wifi_ops` on real hardware | **nothing** - see the Intel driver's README |

Where the vectors' bytes came from: the SAE J.10 bytes were copied by a script from
hostap 2.10's `common_module_tests.c` (which cites the standard). The PBKDF2, PRF, RFC
3394 and RFC 4493 values in `test_vectors.c` were typed in without the documents at hand
and afterwards found identical in hostap 2.10's `crypto_module_tests.c`. **The RFC 3610
packet vectors and the CCMP MPDU vector (key, header, plaintext, expected ciphertext) are
from memory and were not compared with a published copy.** What stands behind them: the
Python `cryptography` package computes the same ciphertexts and tags for the four RFC 3610
inputs, the C code reproduces the CCMP MPDU bytes, and Python agrees with the C code's CCMP
framing (AAD, nonce) on random frames. No test vector for GCMP, TKIP or WEP (no such code).
