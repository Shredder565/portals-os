#!/usr/bin/env python3
"""mkcerts.py OUTDIR - test PKI for core/net/tls (Python 'cryptography' on
OpenSSL): roots (RSA 2048, EC P-256, EC P-384), intermediates, server
certificates for the interop tests, and the X.509 path validation cases
(valid, expired, not yet valid, wrong host, wildcard, missing intermediate,
untrusted root, name constraints, path length, non-CA intermediate, wrong
EKU, CN-only, RSA-PSS signed, 4096-bit RSA). Writes OUTDIR/cases.txt:
    name host expected leaf.pem [intermediate.pem ...]
(expected = x509_error_names index name, e.g. ok, untrusted, hostname...).
Trust anchors for the cases: roots.pem."""
import datetime, ipaddress, os, sys
from cryptography import x509
from cryptography.x509.oid import NameOID, ExtendedKeyUsageOID
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa, ec, padding

OUT = sys.argv[1]
os.makedirs(OUT, exist_ok=True)
NOW = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)
DAY = datetime.timedelta(days=1)
_keys = {}

def key(kind):
    if kind == "rsa2048": return rsa.generate_private_key(65537, 2048)
    if kind == "rsa4096": return rsa.generate_private_key(65537, 4096)
    if kind == "p256": return ec.generate_private_key(ec.SECP256R1())
    if kind == "p384": return ec.generate_private_key(ec.SECP384R1())
    raise ValueError(kind)

def name(cn, o="Portals Test"):
    return x509.Name([x509.NameAttribute(NameOID.COUNTRY_NAME, "CH"), x509.NameAttribute(NameOID.ORGANIZATION_NAME, o),
                      x509.NameAttribute(NameOID.COMMON_NAME, cn)])

def save(fname, cert, k=None):
    with open(os.path.join(OUT, fname + ".pem"), "wb") as f:
        f.write(cert.public_bytes(serialization.Encoding.PEM))
    if k is not None:
        with open(os.path.join(OUT, fname + ".key"), "wb") as f:
            f.write(k.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))

def make(cn, k, issuer=None, ik=None, ca=False, pathlen=None, sans=None, eku=(ExtendedKeyUsageOID.SERVER_AUTH,),
         nb=None, na=None, nc=None, hash_=hashes.SHA256(), pss=False, ku=True, subj=None):
    subject = subj or name(cn)
    b = (x509.CertificateBuilder().subject_name(subject).issuer_name(issuer.subject if issuer else subject)
         .public_key(k.public_key()).serial_number(x509.random_serial_number())
         .not_valid_before(nb or NOW - DAY).not_valid_after(na or NOW + 3650 * DAY))
    b = b.add_extension(x509.BasicConstraints(ca=ca, path_length=pathlen if ca else None), critical=True)
    if ku:
        b = b.add_extension(x509.KeyUsage(digital_signature=not ca, content_commitment=False, key_encipherment=not ca and isinstance(k, rsa.RSAPrivateKey),
                                          data_encipherment=False, key_agreement=False, key_cert_sign=ca, crl_sign=ca,
                                          encipher_only=False, decipher_only=False), critical=True)
    if not ca and eku:
        b = b.add_extension(x509.ExtendedKeyUsage(list(eku)), critical=False)
    if sans:
        alt = [x509.IPAddress(ipaddress.ip_address(s)) if s[0].isdigit() or ":" in s else x509.DNSName(s) for s in sans]
        b = b.add_extension(x509.SubjectAlternativeName(alt), critical=False)
    if nc:
        b = b.add_extension(x509.NameConstraints(permitted_subtrees=[x509.DNSName(d) for d in nc[0]] or None,
                                                 excluded_subtrees=[x509.DNSName(d) for d in nc[1]] or None), critical=True)
    b = b.add_extension(x509.SubjectKeyIdentifier.from_public_key(k.public_key()), critical=False)
    if issuer is not None:
        b = b.add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(ik.public_key()), critical=False)
    signer = ik or k
    if pss:
        return b.sign(signer, hash_, rsa_padding=padding.PSS(mgf=padding.MGF1(hash_), salt_length=hash_.digest_size))
    return b.sign(signer, hash_)

# ---- roots and intermediates ----
k_root_rsa, k_root_ec, k_root_384 = key("rsa2048"), key("p256"), key("p384")
root_rsa = make("Portals Test Root RSA", k_root_rsa, ca=True)
root_ec = make("Portals Test Root EC", k_root_ec, ca=True)
root_384 = make("Portals Test Root P-384", k_root_384, ca=True, hash_=hashes.SHA384())
save("root-rsa", root_rsa, k_root_rsa); save("root-ec", root_ec, k_root_ec); save("root-p384", root_384, k_root_384)
k_int_rsa, k_int_ec = key("rsa2048"), key("p256")
int_rsa = make("Portals Test Intermediate RSA", k_int_rsa, root_rsa, k_root_rsa, ca=True, pathlen=0)
int_ec = make("Portals Test Intermediate EC", k_int_ec, root_ec, k_root_ec, ca=True, pathlen=0)
save("int-rsa", int_rsa, k_int_rsa); save("int-ec", int_ec, k_int_ec)
with open(os.path.join(OUT, "roots.pem"), "wb") as f:
    for c in (root_rsa, root_ec, root_384):
        f.write(c.public_bytes(serialization.Encoding.PEM))

# ---- server certificates for the interop tests (leaf + chain files) ----
HOSTS = ["portals-tls.example", "localhost", "127.0.0.1", "::1"]
def server(fname, kind, issuer, ik, chain, **kw):
    k = key(kind)
    c = make("portals-tls.example", k, issuer, ik, sans=kw.pop("sans", HOSTS), **kw)
    save(fname, c, k); _keys[fname] = k
    with open(os.path.join(OUT, fname + "-chain.pem"), "wb") as f:
        for x in [c] + chain:
            f.write(x.public_bytes(serialization.Encoding.PEM))
    return c
leaf_rsa = server("leaf-rsa", "rsa2048", int_rsa, k_int_rsa, [int_rsa])
leaf_ec = server("leaf-ec", "p256", int_ec, k_int_ec, [int_ec])
leaf_384 = server("leaf-p384", "p384", root_384, k_root_384, [], hash_=hashes.SHA384())
leaf_4096 = server("leaf-rsa4096", "rsa4096", int_rsa, k_int_rsa, [int_rsa], hash_=hashes.SHA384(), pss=True)
leaf_wild = server("leaf-wild", "p256", int_ec, k_int_ec, [int_ec], sans=["*.wild.example"])

# ---- path validation cases ----
cases = []
def case(nm, host, expect, leaf, *chain):
    cases.append(" ".join([nm, host, expect, leaf] + list(chain)))
case("valid-rsa", "portals-tls.example", "ok", "leaf-rsa.pem", "int-rsa.pem")
case("valid-ec", "portals-tls.example", "ok", "leaf-ec.pem", "int-ec.pem")
case("valid-p384", "portals-tls.example", "ok", "leaf-p384.pem")
case("valid-rsa4096-pss", "portals-tls.example", "ok", "leaf-rsa4096.pem", "int-rsa.pem")
case("valid-ip4", "127.0.0.1", "ok", "leaf-ec.pem", "int-ec.pem")
case("valid-ip6", "::1", "ok", "leaf-ec.pem", "int-ec.pem")
case("host-case", "PORTALS-TLS.Example", "ok", "leaf-ec.pem", "int-ec.pem")
case("wrong-host", "other.example", "hostname", "leaf-ec.pem", "int-ec.pem")
case("wrong-ip", "127.0.0.2", "hostname", "leaf-ec.pem", "int-ec.pem")
case("wildcard", "www.wild.example", "ok", "leaf-wild.pem", "int-ec.pem")
case("wildcard-two-labels", "a.b.wild.example", "hostname", "leaf-wild.pem", "int-ec.pem")
case("wildcard-apex", "wild.example", "hostname", "leaf-wild.pem", "int-ec.pem")
case("missing-intermediate", "portals-tls.example", "partial", "leaf-rsa.pem")
case("chain-in-any-order", "portals-tls.example", "ok", "leaf-rsa.pem", "int-ec.pem", "int-rsa.pem")
k = key("p256")
expired = make("portals-tls.example", k, int_ec, k_int_ec, sans=HOSTS, nb=NOW - 900 * DAY, na=NOW - 500 * DAY)
save("expired", expired, k)
with open(os.path.join(OUT, "expired-chain.pem"), "wb") as f:
    f.write(expired.public_bytes(serialization.Encoding.PEM) + int_ec.public_bytes(serialization.Encoding.PEM))
case("expired", "portals-tls.example", "expired", "expired.pem", "int-ec.pem")
k = key("p256")
save("notyet", make("portals-tls.example", k, int_ec, k_int_ec, sans=HOSTS, nb=NOW + 500 * DAY, na=NOW + 900 * DAY), k)
case("not-yet-valid", "portals-tls.example", "expired", "notyet.pem", "int-ec.pem")
k_evil = key("p256")
evil = make("Evil Root", k_evil, ca=True)
save("evil-root", evil, k_evil)
k = key("p256")
save("evil-leaf", make("portals-tls.example", k, evil, k_evil, sans=HOSTS), k)
case("untrusted-root", "portals-tls.example", "untrusted", "evil-leaf.pem", "evil-root.pem")
case("untrusted-self-signed", "portals-tls.example", "untrusted", "evil-root.pem")
# a forged intermediate: right name, wrong key
k_forge = key("p256")
forged = make("Portals Test Intermediate EC", k_forge, root_ec, k_forge, ca=True, pathlen=0)
save("forged-int", forged, k_forge)
k = key("p256")
save("forged-leaf", make("portals-tls.example", k, forged, k_forge, sans=HOSTS), k)
case("forged-intermediate", "portals-tls.example", "signature", "forged-leaf.pem", "forged-int.pem")
# name constraints
k_nc = key("p256")
int_nc = make("Portals Constrained CA", k_nc, root_ec, k_root_ec, ca=True, pathlen=0, nc=(["allowed.example"], ["bad.allowed.example"]))
save("int-nc", int_nc, k_nc)
for nm, host in (("nc-ok", "www.allowed.example"), ("nc-outside", "www.other.example"), ("nc-excluded", "x.bad.allowed.example")):
    k = key("p256")
    save(nm, make(host, k, int_nc, k_nc, sans=[host]), k)
    case(nm, host, "ok" if nm == "nc-ok" else "name-constraints", nm + ".pem", "int-nc.pem")
# path length: root -> int (pathlen 0) -> sub CA -> leaf
k_sub = key("p256")
sub = make("Portals Sub CA", k_sub, int_ec, k_int_ec, ca=True)
save("sub-ca", sub, k_sub)
k = key("p256")
save("leaf-under-sub", make("portals-tls.example", k, sub, k_sub, sans=HOSTS), k)
case("pathlen-exceeded", "portals-tls.example", "basic-constraints", "leaf-under-sub.pem", "sub-ca.pem", "int-ec.pem")
# an end-entity certificate used as a CA
k_noca = key("p256")
noca = make("portals-noca.example", k_noca, int_ec, k_int_ec, sans=["portals-noca.example"])
save("noca", noca, k_noca)
k = key("p256")
save("leaf-under-noca", make("portals-tls.example", k, noca, k_noca, sans=HOSTS), k)
case("non-ca-issuer", "portals-tls.example", "basic-constraints", "leaf-under-noca.pem", "noca.pem", "int-ec.pem")
k = key("p256")
save("client-only", make("portals-tls.example", k, int_ec, k_int_ec, sans=HOSTS, eku=(ExtendedKeyUsageOID.CLIENT_AUTH,)), k)
case("eku-client-only", "portals-tls.example", "usage", "client-only.pem", "int-ec.pem")
k = key("p256")
save("cn-only", make("cn-only.example", k, int_ec, k_int_ec), k)
case("cn-only", "cn-only.example", "ok", "cn-only.pem", "int-ec.pem")
case("cn-only-wrong", "other.example", "hostname", "cn-only.pem", "int-ec.pem")
# ---- a client certificate, and one that names an OCSP responder and a CRL (mkcerts.py OUTDIR BASE-URL: http://127.0.0.1:port) ----
for kind, nm in (("p256", "client-ec"), ("rsa2048", "client-rsa")):
    k = key(kind)
    save(nm, make("Portals Test Client", k, int_ec, k_int_ec, eku=(ExtendedKeyUsageOID.CLIENT_AUTH,)), k)
    with open(os.path.join(OUT, nm + "-chain.pem"), "wb") as f: f.write(open(os.path.join(OUT, nm + ".pem"), "rb").read() + int_ec.public_bytes(serialization.Encoding.PEM))
# ---- revocation: answers of an OCSP responder and CRLs; revoke.txt: kind file certificate issuer expected ----
from cryptography.x509 import ocsp
rev = []
def write(fn, data):
    with open(os.path.join(OUT, fn), "wb") as f: f.write(data)
def answer(fn, expect, cert=leaf_ec, issuer=int_ec, signer=None, sk=None, status=ocsp.OCSPCertStatus.GOOD, this=NOW - DAY, nxt=NOW + 6 * DAY, when=None, reason=None, alg=hashes.SHA1(), certs=None, about=None, h=hashes.SHA256()):
    signer, sk = signer or issuer, sk or k_int_ec
    b = ocsp.OCSPResponseBuilder().add_response(cert=cert, issuer=issuer, algorithm=alg, cert_status=status, this_update=this, next_update=nxt, revocation_time=when, revocation_reason=reason).responder_id(ocsp.OCSPResponderEncoding.HASH, signer)
    if certs: b = b.certificates(certs)
    write(fn, b.sign(sk, h).public_bytes(serialization.Encoding.DER))
    rev.append("ocsp %s %s.pem int-ec.pem %s" % (fn, about or "leaf-ec", expect))
k_resp = key("p256")
resp = make("Portals OCSP Responder", k_resp, int_ec, k_int_ec, eku=(ExtendedKeyUsageOID.OCSP_SIGNING,))
R = ocsp.OCSPCertStatus.REVOKED
answer("ocsp-good.der", "good"); answer("ocsp-sha256.der", "good", alg=hashes.SHA256()); answer("ocsp-no-next.der", "good", this=NOW - DAY / 2, nxt=None)
answer("ocsp-revoked.der", "revoked", status=R, when=NOW - 3 * DAY, reason=x509.ReasonFlags.key_compromise)
answer("ocsp-unknown.der", "unknown", status=ocsp.OCSPCertStatus.UNKNOWN)
answer("ocsp-delegated.der", "good", signer=resp, sk=k_resp, certs=[resp])
answer("ocsp-old.der", "bad", this=NOW - 20 * DAY, nxt=NOW - 10 * DAY); answer("ocsp-future.der", "bad", this=NOW + 2 * DAY); answer("ocsp-no-next-old.der", "bad", this=NOW - 3 * DAY, nxt=None)
answer("ocsp-other-cert.der", "bad", about="leaf-wild"); answer("ocsp-wrong-key.der", "bad", signer=forged, sk=k_forge)
answer("ocsp-not-a-responder.der", "bad", signer=leaf_wild, sk=_keys["leaf-wild"], certs=[leaf_wild])      # a certificate of the same issuer, but not for OCSP
write("ocsp-try-later.der", ocsp.OCSPResponseBuilder.build_unsuccessful(ocsp.OCSPResponseStatus.TRY_LATER).public_bytes(serialization.Encoding.DER))
rev.append("ocsp ocsp-try-later.der leaf-ec.pem int-ec.pem bad")
def crl(fn, expect, serials=(), sk=k_int_ec, issuer=int_ec, this=NOW - DAY, nxt=NOW + 6 * DAY, ext=None):
    b = x509.CertificateRevocationListBuilder().issuer_name(issuer.subject).last_update(this).next_update(nxt)
    for i, n in enumerate(serials):
        r = x509.RevokedCertificateBuilder().serial_number(n).revocation_date(NOW - 2 * DAY)
        b = b.add_revoked_certificate((r.add_extension(x509.CRLReason(x509.ReasonFlags.superseded), False) if i % 2 else r).build())
    if ext: b = b.add_extension(ext, True)
    write(fn, b.sign(sk, hashes.SHA256()).public_bytes(serialization.Encoding.DER))
    rev.append("crl %s leaf-ec.pem int-ec.pem %s" % (fn, expect))
others = [x509.random_serial_number() for _ in range(300)]
crl("crl-empty.der", "good"); crl("crl-others.der", "good", others); crl("crl-revoked.der", "revoked", others + [leaf_ec.serial_number])
crl("crl-old.der", "bad", this=NOW - 20 * DAY, nxt=NOW - 10 * DAY); crl("crl-wrong-key.der", "bad", sk=key("p256")); crl("crl-other-issuer.der", "bad", issuer=int_rsa, sk=k_int_rsa)
crl("crl-delta.der", "bad", ext=x509.DeltaCRLIndicator(1))
crl("crl-idp.der", "good", ext=x509.IssuingDistributionPoint([x509.UniformResourceIdentifier("http://crl.example/x.crl")], None, True, False, None, False, False))
crl("crl-idp-ca-only.der", "bad", ext=x509.IssuingDistributionPoint(None, None, False, True, None, False, False))
with open(os.path.join(OUT, "revoke.txt"), "w") as f: f.write("\n".join(rev) + "\n")
# servers whose certificate says where to ask: BASE/ocsp, BASE/crl/ID.crl (tests/net/tls/webserver.py answers)
if len(sys.argv) > 2:
    for nm, ex in (("rev-ocsp", 1), ("rev-crl", 2), ("rev-good", 1)):
        k = key("p256"); base = sys.argv[2]
        b = (x509.CertificateBuilder().subject_name(name("portals-tls.example")).issuer_name(int_ec.subject).public_key(k.public_key()).serial_number(x509.random_serial_number())
             .not_valid_before(NOW - DAY).not_valid_after(NOW + 365 * DAY).add_extension(x509.SubjectAlternativeName([x509.DNSName("portals-tls.example"), x509.IPAddress(ipaddress.ip_address("127.0.0.1"))]), False))
        if ex == 1: b = b.add_extension(x509.AuthorityInformationAccess([x509.AccessDescription(x509.AuthorityInformationAccessOID.OCSP, x509.UniformResourceIdentifier(base + "/ocsp/" + nm))]), False)
        else: b = b.add_extension(x509.CRLDistributionPoints([x509.DistributionPoint([x509.UniformResourceIdentifier(base + "/crl/" + nm)], None, None, None)]), False)
        c = b.sign(k_int_ec, hashes.SHA256()); save(nm, c, k)
        write(nm + "-chain.pem", c.public_bytes(serialization.Encoding.PEM) + int_ec.public_bytes(serialization.Encoding.PEM))
        write(nm + ".ocsp", ocsp.OCSPResponseBuilder().add_response(cert=c, issuer=int_ec, algorithm=hashes.SHA1(), cert_status=ocsp.OCSPCertStatus.GOOD if nm == "rev-good" else R, this_update=NOW - DAY, next_update=NOW + 6 * DAY,
              revocation_time=None if nm == "rev-good" else NOW - DAY, revocation_reason=None).responder_id(ocsp.OCSPResponderEncoding.HASH, int_ec).sign(k_int_ec, hashes.SHA256()).public_bytes(serialization.Encoding.DER))
        write(nm + ".crl", x509.CertificateRevocationListBuilder().issuer_name(int_ec.subject).last_update(NOW - DAY).next_update(NOW + 6 * DAY).add_revoked_certificate(
              x509.RevokedCertificateBuilder().serial_number(c.serial_number).revocation_date(NOW - DAY).build()).sign(k_int_ec, hashes.SHA256()).public_bytes(serialization.Encoding.DER))
with open(os.path.join(OUT, "cases.txt"), "w") as f:
    f.write("\n".join(cases) + "\n")
print("mkcerts: %d validation cases, certificates in %s" % (len(cases), OUT))
