#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Regenerate test/vectors/sv2_noise_vector.h.

Builds a complete Stratum V2 Noise_NX handshake *independently of the firmware*:
the Noise chain below is transcribed straight from sv2-spec
04-Protocol-Security.md, and only the elliptic-curve primitives come from the
vendored libsecp256k1 (compiled here into a throwaway shared library). The
firmware must reproduce the same bytes, so this is a genuine second opinion
rather than a recording of what the code already does.

Running this is only needed to change the vector; the generated header is
committed. Requires clang or gcc (MSVC is not supported; set PM_CC to pick one)
and the `cryptography` package.

Usage:
    python tools/gen_sv2_noise_vector.py
"""

import ctypes
import hashlib
import hmac
import os
import shutil
import struct
import subprocess
import sys
import tempfile

try:
    from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
except ImportError:  # pragma: no cover - developer tooling
    sys.exit("This script needs the 'cryptography' package: pip install cryptography")

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SECP = os.path.join(REPO, "components", "vendor", "secp256k1")
DEST = os.path.join(REPO, "test", "vectors", "sv2_noise_vector.h")

NAME = b"Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256"

# Fixed, arbitrary key material. Byte patterns chosen to stand out in a dump.
INIT_SEC = bytes(range(1, 33))
INIT_AUX = bytes(range(33, 65))
RESP_E_SEC = bytes([0xA0 + (i % 16) for i in range(32)])
RESP_E_AUX = bytes([0xB0 + (i % 16) for i in range(32)])
RESP_S_SEC = bytes([0xC0 + (i % 16) for i in range(32)])
RESP_S_AUX = bytes([0xD0 + (i % 16) for i in range(32)])
AUTH_SEC = bytes([0x11] * 31 + [0x22])
SIG_AUX = bytes([0x5A] * 32)

VALID_FROM = 1_700_000_000
NOT_VALID_AFTER = 1_700_090_000
NOW_INSIDE = 1_700_045_000

TX_PLAIN = b"pm-miner sv2 transport check"
RX_PLAIN = b"server frame"

SHIM = r"""
#include <string.h>
#include <stdio.h>
#include "secp256k1.h"
#include "secp256k1_ellswift.h"
#include "secp256k1_extrakeys.h"
#include "secp256k1_schnorrsig.h"

void secp256k1_default_illegal_callback_fn(const char *s, void *d){(void)d;fprintf(stderr,"illegal: %s\n",s);}
void secp256k1_default_error_callback_fn(const char *s, void *d){(void)d;fprintf(stderr,"error: %s\n",s);}

static secp256k1_context *ctx = NULL;

EXPORT int ora_init(void){ if(!ctx) ctx = secp256k1_context_create(SECP256K1_CONTEXT_NONE); return ctx != NULL; }

EXPORT int ora_create(unsigned char *ell64, const unsigned char *sec32, const unsigned char *aux32)
{ return secp256k1_ellswift_create(ctx, ell64, sec32, aux32); }

EXPORT int ora_xdh(unsigned char *out32, const unsigned char *a64, const unsigned char *b64,
                   const unsigned char *sec32, int party)
{ return secp256k1_ellswift_xdh(ctx, out32, a64, b64, sec32, party,
                                secp256k1_ellswift_xdh_hash_function_bip324, NULL); }

EXPORT int ora_xonly_pub(unsigned char *out32, const unsigned char *sec32)
{
    secp256k1_keypair kp; secp256k1_xonly_pubkey xo;
    if(!secp256k1_keypair_create(ctx,&kp,sec32)) return 0;
    if(!secp256k1_keypair_xonly_pub(ctx,&xo,NULL,&kp)) return 0;
    return secp256k1_xonly_pubkey_serialize(ctx,out32,&xo);
}

EXPORT int ora_sign32(unsigned char *sig64, const unsigned char *msg32,
                      const unsigned char *sec32, const unsigned char *aux32)
{
    secp256k1_keypair kp;
    if(!secp256k1_keypair_create(ctx,&kp,sec32)) return 0;
    return secp256k1_schnorrsig_sign32(ctx,sig64,msg32,&kp,aux32);
}

EXPORT int ora_ell_to_xonly(unsigned char *out32, const unsigned char *ell64)
{
    secp256k1_pubkey pk; secp256k1_xonly_pubkey xo;
    if(!secp256k1_ellswift_decode(ctx,&pk,ell64)) return 0;
    if(!secp256k1_xonly_pubkey_from_pubkey(ctx,&xo,NULL,&pk)) return 0;
    return secp256k1_xonly_pubkey_serialize(ctx,out32,&xo);
}
"""

DEFINES = [
    "ENABLE_MODULE_ELLSWIFT=1",
    "ENABLE_MODULE_EXTRAKEYS=1",
    "ENABLE_MODULE_SCHNORRSIG=1",
    "ECMULT_WINDOW_SIZE=8",
    "USE_EXTERNAL_DEFAULT_CALLBACKS=1",
    "USE_FORCE_WIDEMUL_INT64=1",
    "SECP256K1_STATIC",
]

SOURCES = [
    os.path.join(SECP, "src", "secp256k1.c"),
    os.path.join(SECP, "src", "precomputed_ecmult.c"),
    os.path.join(SECP, "src", "precomputed_ecmult_gen.c"),
]


def find_compiler():
    """clang/gcc from PM_CC, PATH, or the usual Windows install locations."""
    override = os.environ.get("PM_CC")
    if override:
        return override if os.path.isfile(override) else shutil.which(override)

    for name in ("clang", "gcc", "cc"):
        found = shutil.which(name)
        if found:
            return found

    for candidate in (r"C:\Program Files\LLVM\bin\clang.exe",
                      r"C:\Program Files (x86)\LLVM\bin\clang.exe"):
        if os.path.isfile(candidate):
            return candidate
    return None


def build_shim(workdir):
    """Compile the ellswift/schnorr shim; return the shared-library path."""
    windows = os.name == "nt"
    export = "__declspec(dllexport)" if windows else '__attribute__((visibility("default")))'
    src = os.path.join(workdir, "shim.c")
    with open(src, "w", encoding="utf-8") as fh:
        fh.write("#define EXPORT " + export + "\n" + SHIM)

    lib = os.path.join(workdir, "sv2vec.dll" if windows else "libsv2vec.so")
    clang = find_compiler()
    if clang is None:
        sys.exit("No C compiler found. Put clang/gcc on PATH, or set PM_CC to its full path.")

    cmd = [clang, "-shared", "-O2", "-o", lib, src] + SOURCES
    cmd += ["-I" + os.path.join(SECP, "include"), "-I" + os.path.join(SECP, "src"), "-I" + SECP]
    cmd += ["-D" + d for d in DEFINES]
    cmd += ["-w"]
    if not windows:
        cmd += ["-fPIC"]
    subprocess.run(cmd, check=True)
    return lib


def sha(*parts):
    h = hashlib.sha256()
    for p in parts:
        h.update(p)
    return h.digest()


def hkdf2(ck, ikm):
    """HKDF(chaining_key, input_key_material) -> (output1, output2)."""
    temp = hmac.new(ck, ikm, hashlib.sha256).digest()
    o1 = hmac.new(temp, b"\x01", hashlib.sha256).digest()
    o2 = hmac.new(temp, o1 + b"\x02", hashlib.sha256).digest()
    return o1, o2


def nonce(counter):
    """Noise ChaCha20-Poly1305 nonce: 4 zero bytes then a little-endian u64."""
    return b"\x00" * 4 + counter.to_bytes(8, "little")


def c_array(name, data):
    rows = ",\n    ".join(
        ", ".join("0x{:02X}U".format(b) for b in data[i:i + 12])
        for i in range(0, len(data), 12))
    return "constexpr uint8_t {}[{}] = {{\n    {}\n}};\n\n".format(name, len(data), rows)


def main():
    workdir = tempfile.mkdtemp(prefix="sv2vec-")
    try:
        lib = ctypes.CDLL(build_shim(workdir))
        for fn in ("ora_init", "ora_create", "ora_xdh", "ora_xonly_pub", "ora_sign32",
                   "ora_ell_to_xonly"):
            getattr(lib, fn).restype = ctypes.c_int
        if lib.ora_init() != 1:
            sys.exit("secp256k1 context creation failed")

        def ell(sec, aux):
            out = ctypes.create_string_buffer(64)
            if lib.ora_create(out, sec, aux) != 1:
                sys.exit("ellswift_create failed")
            return out.raw[:64]

        def xdh(a, b, sec, party):
            out = ctypes.create_string_buffer(32)
            if lib.ora_xdh(out, a, b, sec, ctypes.c_int(party)) != 1:
                sys.exit("ellswift_xdh failed")
            return out.raw[:32]

        def xonly_pub(sec):
            out = ctypes.create_string_buffer(32)
            lib.ora_xonly_pub(out, sec)
            return out.raw[:32]

        def sign32(msg, sec, aux):
            out = ctypes.create_string_buffer(64)
            lib.ora_sign32(out, msg, sec, aux)
            return out.raw[:64]

        def ell_to_xonly(e):
            out = ctypes.create_string_buffer(32)
            lib.ora_ell_to_xonly(out, e)
            return out.raw[:32]

        init_ell = ell(INIT_SEC, INIT_AUX)
        resp_e_ell = ell(RESP_E_SEC, RESP_E_AUX)
        resp_s_ell = ell(RESP_S_SEC, RESP_S_AUX)
        auth_pub = xonly_pub(AUTH_SEC)
        server_static_xonly = ell_to_xonly(resp_s_ell)

        # --- the Noise chain, straight from the spec ---------------------------
        ck = sha(NAME)                 # h = HASH(protocolName); ck = h
        h = sha(sha(NAME))             # h = HASH(h)
        h = sha(h, init_ell)           # act 1: MixHash(e.public_key)
        h = sha(h)                     # act 1 step 4: EncryptAndHash(empty payload)
        h = sha(h, resp_e_ell)         # act 2: MixHash(re.public_key)

        ck, k = hkdf2(ck, xdh(init_ell, resp_e_ell, INIT_SEC, 0))          # MixKey(ee)
        enc_static = ChaCha20Poly1305(k).encrypt(nonce(0), resp_s_ell, h)
        h = sha(h, enc_static)                                            # MixHash(ciphertext)

        ck, k = hkdf2(ck, xdh(init_ell, resp_s_ell, INIT_SEC, 0))          # MixKey(es)
        cert_body = struct.pack("<HII", 0, VALID_FROM, NOT_VALID_AFTER)
        sig = sign32(sha(cert_body + server_static_xonly), AUTH_SEC, SIG_AUX)
        cert = cert_body + sig
        assert len(cert) == 74, len(cert)
        enc_cert = ChaCha20Poly1305(k).encrypt(nonce(0), cert, h)
        h = sha(h, enc_cert)

        act2 = resp_e_ell + enc_static + enc_cert
        assert len(act2) == 234, len(act2)

        send_key, recv_key = hkdf2(ck, b"")   # Split(): initiator sends with the first

        tx0 = ChaCha20Poly1305(send_key).encrypt(nonce(0), TX_PLAIN, None)
        tx1 = ChaCha20Poly1305(send_key).encrypt(nonce(1), TX_PLAIN, None)
        rx0 = ChaCha20Poly1305(recv_key).encrypt(nonce(0), RX_PLAIN, None)

        out = ["""// Generated by tools/gen_sv2_noise_vector.py -- do not edit by hand.
//
// A complete Noise_NX handshake built independently of the firmware: the chain
// is transcribed from sv2-spec 04-Protocol-Security.md and only the
// elliptic-curve primitives come from libsecp256k1. If the firmware and this
// vector disagree, the firmware is wrong.

#pragma once

#include <cstdint>

namespace Sv2NoiseVector
{

"""]
        out.append(c_array("kInitiatorSecret", INIT_SEC))
        out.append(c_array("kInitiatorAux", INIT_AUX))
        out.append(c_array("kExpectedAct1", init_ell))
        out.append(c_array("kAct2", act2))
        out.append(c_array("kAuthorityPubkey", auth_pub))
        out.append(c_array("kServerStaticXonly", server_static_xonly))
        out.append(c_array("kTxPlaintext", TX_PLAIN))
        out.append(c_array("kTxCiphertextNonce0", tx0))
        out.append(c_array("kTxCiphertextNonce1", tx1))
        out.append(c_array("kRxPlaintext", RX_PLAIN))
        out.append(c_array("kRxCiphertextNonce0", rx0))
        out.append("constexpr uint32_t kValidFrom = {}U;\n".format(VALID_FROM))
        out.append("constexpr uint32_t kNotValidAfter = {}U;\n".format(NOT_VALID_AFTER))
        out.append("constexpr uint32_t kNowInsideWindow = {}U;\n".format(NOW_INSIDE))
        out.append("\n} // namespace Sv2NoiseVector\n")

        os.makedirs(os.path.dirname(DEST), exist_ok=True)
        with open(DEST, "w", encoding="utf-8") as fh:
            fh.write("".join(out))
        print("wrote", DEST)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    main()
