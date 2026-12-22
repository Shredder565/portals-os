# TLS, certificates and HTTPS in Portals Core

Everything here is written for Portals. No OpenSSL, mbedTLS or BearSSL code is used. It runs in user mode,
inside `portals.dll`, and the same sources build on the host for the tests.

| Layer | Files | What programs see |
| --- | --- | --- |
| Primitives | `hash.c` (SHA-1/256/384/512, HMAC, HKDF, TLS 1.2 PRF, PBKDF2), `aes.c` (AES-128/192/256, GCM), `chacha.c` (ChaCha20-Poly1305), `x25519.c`, `ec.c` (P-256/P-384 ECDH + ECDSA, RFC 6979), `rsa.c` (bignum, PKCS #1 v1.5 + PSS, 1024..8192 bits) | `bcrypt.dll` (`win32/bcrypt`) |
| X.509 | `x509.c`: DER, certificates, PEM, PKCS #1/#8/SEC 1 keys, the store, path validation | `crypt32.dll` (`win32/crypt32`) |
| TLS | `tls.c`: TLS 1.3 + 1.2 client and server, record layer, key schedules | `secur32.dll` / `sspicli.dll` Schannel (`win32/secur32`) |
| HTTP | `../http/http.c` (HTTP/1.1 client), `../http/inflate.c` (DEFLATE/zlib/gzip), `../http/netio_win.c` (Winsock) | `winhttp.dll`, `wininet.dll`, `urlmon.dll` |
| Firewall | `../fw.c` (kernel packet filter), `../fwuser.c` (registry rules) | `firewall` command (`win32/ws2_32/apps/firewall.c`) |

`win32/*/user/tls_*.c` and `http_*.c` are one-line wrappers that include these files.

## Protocols

- **TLS 1.3**: `TLS_AES_128_GCM_SHA256`, `TLS_AES_256_GCM_SHA384` and `TLS_CHACHA20_POLY1305_SHA256`.
  Key exchange uses X25519, secp256r1 or secp384r1. The client sends an X25519 share and goes through a
  HelloRetryRequest if the server wants another group. The client also sends the middlebox-compatibility
  session id and CCS. KeyUpdate is answered. NewSessionTicket is accepted and ignored.
- **TLS 1.2**: ECDHE-ECDSA and ECDHE-RSA with AES-128-GCM, AES-256-GCM and ChaCha20-Poly1305. Extended
  master secret (RFC 7627) and the renegotiation-info SCSV are used. Renegotiation is refused. A client
  that also offers 1.3 checks the downgrade sentinel.
- **Signatures**: ECDSA P-256/P-384, RSA-PSS (rsae) and RSA PKCS #1 v1.5 (TLS 1.2 and certificates only).
  Certificates signed with SHA-1 are refused; root self-signatures are not checked.
- **Other features**: SNI and ALPN. Clients offer `http/1.1` (WinHTTP does). No HTTP/2.
- **Server**: the same engine works as a server; host tests use it against `openssl s_client`. Schannel's
  `AcceptSecurityContext` is not connected yet, because crypt32 has no private-key storage (see "Not done").

## Certificates (crypt32)

- **Trust anchors**: `C:\PORTALS\SYSTEM\certs.pem` plus the registry Root stores.
  - `certs.pem` is made by `mkroots.sh` from the build host's `/usr/share/ca-certificates/mozilla/*.crt`,
    which is Mozilla's list (117 roots). It deliberately does not use `/etc/ssl/certs/ca-certificates.crt`,
    because that bundle also contains local additions. On the build machine used here those were three
    TLS-interception CAs.
  - Registry Root stores: `HKLM\SOFTWARE\Microsoft\SystemCertificates\{ROOT,AuthRoot}\Certificates\<SHA-1>\Blob`
    and the HKCU `Root` store. These use Windows' layout and serialized-property blob format.
    `certutil -addstore root FILE` writes there.
- **Path validation** checks:
  - chain building in any order, with Authority/Subject Key Identifier preference
  - signatures
  - validity periods of every certificate
  - basicConstraints (cA, pathLenConstraint)
  - keyUsage and extendedKeyUsage, including EKU on intermediates
  - name constraints (dNSName and iPAddress subtrees)
  - critical extensions it does not know
  - host names: subjectAltName dNSName and iPAddress, one leftmost wildcard label, no `*.tld`. The CN is
    used only when there is no dNSName, as Windows does.
- **Errors** map to `CERT_TRUST_*`, `CERT_E_*`, `SEC_E_*`, `ERROR_WINHTTP_SECURE_FAILURE` plus the callback
  flags, and `ERROR_INTERNET_*`.

## Side channels and other security notes

- **AES**: no lookup tables. The portable code computes SubBytes as x^254 in GF(2^8) with branch-free
  arithmetic on eight bytes at a time (SWAR), then the affine map. With AES-NI (CPUID) the rounds use
  AESENC. GHASH uses masked bit-serial 64x64 carry-less multiplies, or PCLMULQDQ. The portable AES is slow
  (a few MB/s), so a client without AES-NI prefers ChaCha20.
- **ChaCha20, Poly1305, X25519 (ladder with masked swaps), SHA-2 and HMAC**: no secret-dependent branches
  or memory indexes. Tag and Finished comparisons are constant time.
- **P-256/P-384**:
  - Montgomery field arithmetic with masked reductions.
  - Secret scalars use a fixed 4-bit window, and the table read touches all 16 entries.
  - Point addition branches only on the "same point" case, which scalars below the group order cannot reach.
  - ECDSA nonces are deterministic (RFC 6979), so the random generator cannot leak the key.
  - Verification is variable time.
- **RSA private operations**:
  - CRT with base blinding (r^e · c).
  - Fixed-window exponentiation with whole-table reads.
  - The result is checked with the public exponent before release, against fault attacks.
  - The blinding inverse uses a variable-time binary GCD on the random value.
  - Verification is variable time.
- **Assumptions**: x86-64 `MUL` is constant time. The compiler is trusted not to turn masks back into
  branches; nothing checks the generated code.
- **Not addressed**: power/EM analysis, and fault attacks other than the RSA check.
- **Randomness**: advapi32's ChaCha20 generator, seeded from RDSEED/RDRAND and TSC jitter, provides
  ephemeral keys, randoms, blinding and PSS salts. Without RDRAND (old CPUs, plain QEMU `qemu64`) only TSC
  jitter seeds it, which is weaker.
- **Revocation**: no CRL or OCSP checking. Certificates are not marked as checked for revocation either.
- **WinHTTP / WinINet redirects**: an HTTPS → HTTP redirect is not followed (WinHTTP's default policy).
  Bodies without `close_notify` are accepted at TCP close; Content-Length and chunked framing are checked.

## Firewall (kernel)

- **Defaults**:
  - Inbound packets that belong to our connections are allowed: TCP to existing connections, and UDP to a
    socket that has sent something.
  - Loopback, our own addresses, ICMP/ICMPv6, and the kernel's own listening services (shell `echod`) are
    allowed.
  - Any other inbound TCP SYN or UDP datagram is dropped silently: no RST or port-unreachable, like Windows.
- **Rules**:
  - Fields: allow/block, tcp/udp/any, a port range, and a program (or `*`). Block wins.
  - Rules are stored in the registry as `HKLM\SYSTEM\CurrentControlSet\Services\SharedAccess\Parameters\FirewallPolicy\FirewallRules`.
    Values look like `v1|Action=Allow|Dir=In|Protocol=6|LPort=5555|App=fwtest.exe|Active=TRUE|`, and
    `EnableFirewall` switches filtering on or off.
- **Loading**: the rules reach the kernel (`NET_SYS_FW`) when a program first calls `listen()`/`bind()`
  (ws2_32), and whenever `firewall add|delete|on|off|reload` runs.
- **Logging**: a program that listens without an allowing rule is logged once, and each dropped attempt is
  logged (rate-limited): `[firewall] blocked inbound TCP 10.0.2.2:57298 -> port 5555 (fwtest.exe): no rule allows it`.

## Tests

`tests/net/tls/run.sh` (in `test.sh`'s extra tests) runs the following.

- **Host tests**, built with ASan/UBSan:
  - Official vectors: FIPS 180-4, RFC 4231, RFC 5869, FIPS 197, the GCM specification, RFC 8439, RFC 7748
    (including the 1000-iteration vector), RFC 6979, RFC 6070, and the RFC 8448 key schedule.
  - OpenSSL-generated vectors: random-length AES-GCM and ChaCha20-Poly1305, X25519, P-256/P-384 ECDH and
    deterministic ECDSA, RSA 2048/3072/4096 PKCS #1 and PSS, HKDF and PBKDF2. Both the AES-NI and the
    portable paths are tested.
  - 27 X.509 cases (valid, expired, not yet valid, wrong host, wildcard, missing intermediate, untrusted
    root, forged intermediate, name constraints, pathLen, non-CA issuer, wrong EKU, CN-only, PSS-signed
    4096-bit). All 117 Mozilla roots are also parsed.
  - Our client against our server: 15 configurations, including HelloRetryRequest, KeyUpdate and refusals.
  - 46 connections against `openssl s_server`/`s_client`: every TLS 1.3 suite with RSA, P-256, P-384 and
    RSA-4096 certificates; the six TLS 1.2 suites; each group; ALPN; refusals.
  - The HTTP client against `webserver.py`.
- **QEMU tests** (`run-qemu.py`): Windows programs built with mingw-w64 against the real import libraries.
  - `tlsget` (WinHTTP: sync, async, gzip, redirects, POST, certificate errors and ignore flags)
  - `inetget` (WinINet)
  - `urldl` (URLDownloadToFileW)
  - `schan` (the classic Schannel loop, against OpenSSL TLS 1.2/1.3 and Python)
  - `cngtest` (bcrypt)
  - the firewall: a connection dropped, then accepted after `firewall add`

## Not done yet / next

- **Schannel server**: `AcceptSecurityContext` needs certificate contexts with private keys
  (`PFXImportCertStore` / CNG key storage). The engine side is ready.
- **Session resumption**: TLS 1.3 PSK and TLS 1.2 tickets; 0-RTT.
- **Client certificates**: an empty certificate is sent when the server asks for one.
- **Revocation**: CRL and OCSP, including stapling.
- **Algorithms**: P-521, Ed25519 certificates, RSA-PSS certificate keys (`rsa_pss_pss_*`), and
  ML-KEM hybrid key exchange.
- **WinHTTP**: a keep-alive connection pool, proxies, HTTP/2, authentication schemes, and cookies.
- **WinINet**: a cache and asynchronous mode.
- **Performance**: a faster constant-time AES without AES-NI (bitsliced), and CLMUL-free GHASH with tables
  kept constant time.
