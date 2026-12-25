#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Route 1 (Locked Bootloader / Verified Green) AVB v1.0 boot_a signer & strict guard for TB322FC (elden).

Hard safety invariants enforced on both sign and verify:
  - Partition size MUST be exactly 100,663,296 bytes (96 MiB = LUN4:113318+24576).
  - Algorithm MUST be SHA256_RSA4096 (alg=2) with AOSP testkey SHA-1 2597c218aae470a130f61162feaae70afd97f011.
  - rollback_index MUST equal 0 (refuses > 0 to prevent permanently raising RPMB anti-rollback floor!).
  - flags MUST equal 0 and rollback_index_location MUST equal 0 (chained by vbmeta parent location 3).
  - Hash descriptor digest MUST match payload bytes, and boot properties MUST match reference stock boot.img.
"""
import argparse
import hashlib
import math
from pathlib import Path
import struct
import sys

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa

EXPECTED_PUBKEY_SHA1 = "2597c218aae470a130f61162feaae70afd97f011"
PARTITION_BYTES = 100663296  # 96 MiB (24576 * 4096)
EXPECTED_ROLLBACK_INDEX = 0
EXPECTED_FLAGS = 0
EXPECTED_LOCATION = 0
EXPECTED_ALG = 2  # AVB_ALGORITHM_TYPE_SHA256_RSA4096
BLOCK_SIZE = 4096


def round_up(val: int, align: int) -> int:
    return ((val + align - 1) // align) * align


def encode_avb_pubkey(pub: rsa.RSAPublicKey) -> bytes:
    nums = pub.public_numbers()
    n = nums.n
    e = nums.e
    if e != 65537 or n.bit_length() != 4096:
        raise ValueError(f"Expected RSA-4096 e=65537, got {n.bit_length()}-bit e={e}")
    n_bytes = n.to_bytes(512, "big")
    n0inv = (-pow(n, -1, 1 << 32)) & 0xFFFFFFFF
    rr = pow(1 << 4096, 2, n).to_bytes(512, "big")
    return struct.pack(">II", 4096, n0inv) + n_bytes + rr


def parse_avb_boot(path: Path) -> dict:
    data = path.read_bytes()
    size = len(data)
    if size != PARTITION_BYTES:
        raise ValueError(f"Unexpected boot image size {size} (expected {PARTITION_BYTES})")
    footer = data[-64:]
    if footer[:4] != b"AVBf":
        raise ValueError("Missing AVBf footer")
    f_maj, f_min, orig_size, vb_off, vb_len = struct.unpack_from(">IIQQQ", footer, 4)
    if (f_maj, f_min) != (1, 0):
        raise ValueError(f"Unsupported footer version {f_maj}.{f_min}")
    if not (256 <= vb_len <= (1 << 20) and orig_size <= vb_off and vb_off + vb_len <= size - 64):
        raise ValueError("Invalid AVB footer bounds")
    blob = data[vb_off : vb_off + vb_len]
    if blob[:4] != b"AVB0":
        raise ValueError("Missing AVB0 header")
    auth_sz, aux_sz = struct.unpack_from(">QQ", blob, 12)
    alg = struct.unpack_from(">I", blob, 28)[0]
    if alg != EXPECTED_ALG:
        raise ValueError(f"Algorithm {alg} != SHA256_RSA4096 (2)")
    if 256 + auth_sz + aux_sz > len(blob):
        raise ValueError("AVB auth/aux extends past metadata")

    auth = blob[256 : 256 + auth_sz]
    aux = blob[256 + auth_sz : 256 + auth_sz + aux_sz]
    h_off, h_len, s_off, s_len = struct.unpack_from(">QQQQ", blob, 32)
    pk_off, pk_len = struct.unpack_from(">QQ", blob, 64)
    desc_off, desc_len = struct.unpack_from(">QQ", blob, 96)
    rb = struct.unpack_from(">Q", blob, 112)[0]
    flags, loc = struct.unpack_from(">II", blob, 120)

    if flags != EXPECTED_FLAGS:
        raise ValueError(f"Refusing non-zero AVB flags={flags}")
    if loc != EXPECTED_LOCATION:
        raise ValueError(f"Refusing non-zero footer rollback_index_location={loc}")
    if rb != EXPECTED_ROLLBACK_INDEX:
        raise ValueError(f"REFUSING rollback_index={rb} (must be {EXPECTED_ROLLBACK_INDEX} to protect RPMB floor!)")

    stored_hash = auth[h_off : h_off + h_len]
    signature = auth[s_off : s_off + s_len]
    pk = aux[pk_off : pk_off + pk_len]
    pk_sha1 = hashlib.sha1(pk).hexdigest()
    if pk_sha1 != EXPECTED_PUBKEY_SHA1:
        raise ValueError(f"Public key SHA-1 {pk_sha1} != expected testkey {EXPECTED_PUBKEY_SHA1}")

    signed_payload = blob[:256] + aux
    calc_hash = hashlib.sha256(signed_payload).digest()
    if calc_hash != stored_hash:
        raise ValueError("AVB header+aux SHA-256 mismatch")

    n_bits = struct.unpack_from(">I", pk, 0)[0]
    if n_bits != 4096 or len(pk) != 1032:
        raise ValueError("Invalid RSA-4096 public key blob")
    pub = rsa.RSAPublicNumbers(65537, int.from_bytes(pk[8:520], "big")).public_key()
    pub.verify(signature, signed_payload, padding.PKCS1v15(), hashes.SHA256())

    desc = aux[desc_off : desc_off + desc_len]
    cur = 0
    props = {}
    hashes_map = {}
    while cur < len(desc):
        tag, flen = struct.unpack_from(">QQ", desc, cur)
        d = desc[cur : cur + 16 + flen]
        if tag == 0:
            kl, vl = struct.unpack_from(">QQ", d, 16)
            k = d[32 : 32 + kl].decode("ascii")
            v = d[32 + kl + 1 : 32 + kl + 1 + vl].decode("ascii")
            props[k] = v
        elif tag == 2:
            img_sz = struct.unpack_from(">Q", d, 16)[0]
            alg_name = d[24:56].rstrip(b"\0").decode("ascii")
            nl, sl, dl, hflags = struct.unpack_from(">IIII", d, 56)
            pname = d[132 : 132 + nl].decode("ascii")
            salt = d[132 + nl : 132 + nl + sl]
            digest = d[132 + nl + sl : 132 + nl + sl + dl]
            if alg_name != "sha256" or dl != 32:
                raise ValueError(f"Unsupported hash descriptor alg={alg_name}")
            actual = hashlib.sha256(salt + data[:img_sz]).digest()
            if actual != digest:
                raise ValueError(f"Payload hash mismatch for partition {pname}")
            hashes_map[pname] = {"size": img_sz, "salt": salt.hex(), "digest": digest.hex()}
        cur += 16 + flen

    if "boot" not in hashes_map:
        raise ValueError("Missing boot hash descriptor")
    if hashes_map["boot"]["size"] != orig_size:
        raise ValueError("Footer original_image_size != hash descriptor image_size")

    return {
        "path": str(path),
        "size": size,
        "sha256": hashlib.sha256(data).hexdigest(),
        "original_image_size": orig_size,
        "vbmeta_offset": vb_off,
        "vbmeta_size": vb_len,
        "rollback_index": rb,
        "flags": flags,
        "location": loc,
        "pubkey_sha1": pk_sha1,
        "props": props,
        "boot_hash": hashes_map["boot"],
    }


def make_prop_desc(key: str, val: str) -> bytes:
    kb = key.encode("ascii")
    vb = val.encode("ascii")
    body = struct.pack(">QQ", len(kb), len(vb)) + kb + b"\0" + vb + b"\0"
    pad = (-len(body)) % 8
    body += b"\0" * pad
    return struct.pack(">QQ", 0, len(body)) + body


def make_hash_desc(pname: str, payload: bytes, salt: bytes) -> bytes:
    pb = pname.encode("ascii")
    digest = hashlib.sha256(salt + payload).digest()
    alg_field = b"sha256".ljust(32, b"\0")
    # Tag 2: image_size(Q), hash_algorithm(32s), partition_name_len(I), salt_len(I), digest_len(I), flags(I), reserved(60s)
    inner = struct.pack(">Q32sIIII60s", len(payload), alg_field, len(pb), len(salt), len(digest), 0, b"\0" * 60)
    body = inner + pb + salt + digest
    pad = (-len(body)) % 8
    body += b"\0" * pad
    return struct.pack(">QQ", 2, len(body)) + body


def sign_boot(raw_path: Path, out_path: Path, key_path: Path, ref_path: Path) -> dict:
    ref = parse_avb_boot(ref_path)
    priv = serialization.load_pem_private_key(key_path.read_bytes(), password=None)
    pk_blob = encode_avb_pubkey(priv.public_key())
    if hashlib.sha1(pk_blob).hexdigest() != EXPECTED_PUBKEY_SHA1:
        raise ValueError("Provided private key does NOT match expected AOSP testkey!")

    payload = raw_path.read_bytes()
    orig_size = len(payload)
    vb_off = round_up(orig_size, BLOCK_SIZE)

    salt = hashlib.sha256(b"elden-boot-salt:" + payload[:4096] + struct.pack(">Q", orig_size)).digest()
    desc_blob = make_hash_desc("boot", payload, salt)
    for k, v in ref["props"].items():
        desc_blob += make_prop_desc(k, v)

    aux_raw = desc_blob + pk_blob
    aux_sz = round_up(len(aux_raw), 64)
    aux = aux_raw.ljust(aux_sz, b"\0")
    desc_off, desc_len = 0, len(desc_blob)
    pk_off, pk_len = len(desc_blob), len(pk_blob)

    h_off, h_len = 0, 32
    s_off, s_len = 32, 512
    auth_sz = round_up(32 + 512, 64)

    release = b"avbtool 1.3.0".ljust(48, b"\0")
    header = struct.pack(
        ">4sIIQQIQQQQQQQQQQQII48s80s",
        b"AVB0", 1, 0,
        auth_sz, aux_sz, EXPECTED_ALG,
        h_off, h_len, s_off, s_len,
        pk_off, pk_len, 0, 0,
        desc_off, desc_len,
        EXPECTED_ROLLBACK_INDEX, EXPECTED_FLAGS, EXPECTED_LOCATION,
        release, b"\0" * 80,
    )
    assert len(header) == 256
    signed_payload = header + aux
    h_digest = hashlib.sha256(signed_payload).digest()
    sig = priv.sign(signed_payload, padding.PKCS1v15(), hashes.SHA256())
    auth = (h_digest + sig).ljust(auth_sz, b"\0")
    vbmeta_blob = header + auth + aux
    vb_len = len(vbmeta_blob)

    if vb_off + vb_len + 64 > PARTITION_BYTES:
        raise ValueError(f"Payload too large ({orig_size} B) to fit in 96 MiB boot_a with AVB footer")

    footer = struct.pack(
        ">4sIIQQQ28s",
        b"AVBf", 1, 0, orig_size, vb_off, vb_len, b"\0" * 28,
    )
    assert len(footer) == 64

    out = bytearray(PARTITION_BYTES)
    out[:orig_size] = payload
    out[vb_off : vb_off + vb_len] = vbmeta_blob
    out[-64:] = footer
    out_path.write_bytes(out)

    # Mandatory self-verification
    verified = parse_avb_boot(out_path)
    if verified["props"] != ref["props"]:
        raise ValueError("Signed image props mismatch reference stock boot.img")
    return verified


def main():
    import json
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    v = sub.add_parser("verify", help="Strictly verify a 96 MiB signed boot_a image")
    v.add_argument("image", type=Path)
    v.add_argument("--reference", type=Path, help="Optional stock boot.img to enforce identical props")
    s = sub.add_parser("sign", help="Sign a raw Android boot image for Route 1 locked BL (rb=0)")
    s.add_argument("--input", type=Path, required=True)
    s.add_argument("--output", type=Path, required=True)
    s.add_argument("--key", type=Path, required=True)
    s.add_argument("--reference", type=Path, required=True)
    args = ap.parse_args()
    try:
        if args.cmd == "verify":
            info = parse_avb_boot(args.image)
            if args.reference:
                ref = parse_avb_boot(args.reference)
                if info["props"] != ref["props"]:
                    raise ValueError("boot props differ from reference stock boot.img")
            print(json.dumps(info, indent=2))
        else:
            info = sign_boot(args.input, args.output, args.key, args.reference)
            print(json.dumps(info, indent=2))
    except Exception as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
