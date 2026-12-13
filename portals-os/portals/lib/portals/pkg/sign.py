"""Ed25519 signatures of the repository index, with the openssl command.

openssl is always on Portals (Debian's ca-certificates depends on it), and
OpenSSL 3 signs and verifies Ed25519 directly (`pkeyutl -rawin`). The
signature is the raw 64 bytes, in index.json.sig next to index.json.

Trusted public keys (PEM) are read from
    /usr/share/portals/pkg/keys/*.pem   shipped by the portals package
    /etc/portals/pkg/keys/*.pem         added by the administrator
Any one of them verifying the index is enough (key rotation: ship the new key
one release before signing with it).
"""
import glob
import os
import subprocess
import tempfile

KEY_DIRS = ("usr/share/portals/pkg/keys", "etc/portals/pkg/keys")


class SignatureError(RuntimeError):
    pass


def trusted_keys(root="/"):
    keys = []
    for d in KEY_DIRS:
        for k in sorted(glob.glob(os.path.join(root, d, "*.pem"))):
            try:
                with open(k) as f:
                    if "BEGIN PUBLIC KEY" in f.read():
                        keys.append(k)
            except OSError:
                pass
    return keys


def _openssl(args):
    try:
        r = subprocess.run(["openssl", *args], capture_output=True)
    except OSError as e:
        raise SignatureError(f"openssl is not installed ({e})") from None
    return r.returncode, (r.stdout or b"") + (r.stderr or b"")


def verify(data, sig, keys):
    """Path of the key that verifies SIG over DATA; raises SignatureError."""
    if not keys:
        raise SignatureError("no trusted repository keys are installed "
                             "(/usr/share/portals/pkg/keys/*.pem)")
    if len(sig) != 64:
        raise SignatureError("the index signature has the wrong size")
    with tempfile.TemporaryDirectory(prefix="ppkg-sig-") as tmp:
        dpath, spath = os.path.join(tmp, "data"), os.path.join(tmp, "sig")
        with open(dpath, "wb") as f:
            f.write(data)
        with open(spath, "wb") as f:
            f.write(sig)
        for k in keys:
            rc, out = _openssl(["pkeyutl", "-verify", "-pubin", "-inkey", k, "-rawin",
                                "-in", dpath, "-sigfile", spath])
            if rc == 0 and b"Signature Verified Successfully" in out:
                return k
    raise SignatureError("the repository index is not signed by a trusted key")


def sign(data, private_key_path):
    """Raw Ed25519 signature (builder side, CI: the key comes from a secret)."""
    with tempfile.TemporaryDirectory(prefix="ppkg-sig-") as tmp:
        dpath, spath = os.path.join(tmp, "data"), os.path.join(tmp, "sig")
        with open(dpath, "wb") as f:
            f.write(data)
        rc, out = _openssl(["pkeyutl", "-sign", "-inkey", private_key_path, "-rawin",
                            "-in", dpath, "-out", spath])
        if rc != 0:
            raise SignatureError(f"signing failed: {out.decode(errors='replace').strip()}")
        with open(spath, "rb") as f:
            return f.read()


def generate(private_path, public_path):
    """A new key pair (tests and the user's one-time setup)."""
    rc, out = _openssl(["genpkey", "-algorithm", "ed25519", "-out", private_path])
    if rc != 0:
        raise SignatureError(out.decode(errors="replace"))
    os.chmod(private_path, 0o600)
    rc, out = _openssl(["pkey", "-in", private_path, "-pubout", "-out", public_path])
    if rc != 0:
        raise SignatureError(out.decode(errors="replace"))
