"""
TLS for fake servers the engine reaches through libcurl, which it contacts over https only: a
throwaway CA, and a preloaded library that makes the engine trust it (see trust_test_ca.c).
The system trust stores are never touched, so nothing here needs root or outlives the process.
"""
import functools
import ssl
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
MAKE_LOCAL_CA = HERE.parents[1] / "certificates" / "make_local_ca.sh"


@dataclass
class LocalTLS:
    server_context: ssl.SSLContext   # a certificate for 127.0.0.1 and the names in make_local_ca.sh
    engine_env: dict                 # makes the engine trust it


def _run(command: list):
    result = subprocess.run([str(c) for c in command], capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError(f"{command[0]} failed, which the https fakes need: {result.stderr[-800:]}")


def _build_preload(out: Path) -> dict:
    source = HERE / "trust_test_ca.c"
    if sys.platform == "darwin":
        _run(["cc", "-dynamiclib", "-o", out / "trust.dylib", source, "-lcurl", "-framework", "Security",
              "-framework", "CoreFoundation"])
        return {"DYLD_INSERT_LIBRARIES": str(out / "trust.dylib")}
    _run(["cc", "-shared", "-fPIC", "-o", out / "trust.so", source, "-ldl"])
    return {"LD_PRELOAD": str(out / "trust.so")}


@functools.lru_cache(maxsize=None)
def _directory() -> tempfile.TemporaryDirectory:
    return tempfile.TemporaryDirectory(prefix="mailsync-tls-")


@functools.lru_cache(maxsize=None)
def local_tls() -> LocalTLS:
    """One CA per test process, deleted when it exits."""
    out = Path(_directory().name)
    _run(["bash", MAKE_LOCAL_CA, out])
    (out / "root.der").write_bytes(ssl.PEM_cert_to_DER_cert((out / "root.crt").read_text()))
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(out / "chain.pem", out / "leaf.key")
    env = {"HARNESS_CA_PEM": str(out / "root.crt"), "HARNESS_CA_DER": str(out / "root.der")}
    return LocalTLS(context, {**env, **_build_preload(out)})


@functools.lru_cache(maxsize=None)
def untrusted_server_context() -> ssl.SSLContext:
    """A self-signed certificate for 127.0.0.1, which no CA the engine trusts has signed: a NAS
    or a home server with the certificate it came with."""
    out = Path(_directory().name) / "untrusted"
    out.mkdir(exist_ok=True)
    _run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=127.0.0.1",
          "-addext", "subjectAltName=IP:127.0.0.1", "-keyout", out / "key.pem", "-out", out / "cert.pem"])
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(out / "cert.pem", out / "key.pem")
    return context
