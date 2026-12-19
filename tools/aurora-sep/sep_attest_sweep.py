#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Self-contained read-only SEP hardware attestation sweep for /dev/sep-attest-probe.

Strictly read-only and zero external dependencies:
  - Dumps read-only device-tree boot-security properties and local-policy-manifest
    into --out-dir.
  - Queries INFO_CMD plus allowlisted read-only SKS operations:
      * oskgp: SIK (1,1), UIK (2,2), OIK (6,2), DAK (9,2), SDAK (10,2)
      * oska:  DAK (9,2) with salt/nosalt/skni=true/skni=false/tampered d,
               UIK (2,2) with salt/nosalt/skni=true/skni=false/tampered d,
               SIK (1,1), SDAK (10,2), OIK (6,2)
      * osa / oa: salt and nosalt
      * osks (negative signing-oracle check): DAK (9,2), SDAK (10,2),
               UIK (2,2), SIK (1,1), OIK (6,2)
  - Classifies each returned blob as plaintext Header v0
    (SEQUENCE { SEQUENCE { INTEGER 1, ... } }) vs ECIES v2
    (SEQUENCE { INTEGER 2, ... }), checks whether b"tbpm" + reversed(dt_tbpm)
    and the caller nonce appear inside oska_dak_salt.bin and
    oska_dak_tampered_d.bin, writes all raw .bin blobs and report.json into
    --out-dir, and prints a compact JSON summary.
"""

from __future__ import annotations

import argparse
import ctypes
import fcntl
import glob
import hashlib
import json
import os
import platform
import secrets
import struct
import sys
from pathlib import Path
from typing import Any, Dict, Optional, Tuple

DEV_PATH = "/dev/sep-attest-probe"

INFO_CMD = 0x8020_4100
SKS_CMD = 0xC048_4102

# Strictly allowlisted SKS ops (must match drivers/soc/apple/attest_probe.rs).
OP_OSKGP = 2
OP_OSKA = 4
OP_OSKS = 5
OP_OA = 7
OP_OSA = 8

SKS_FLAG_SKNI_TRUE = 1 << 1
SKS_FLAG_SKNI_FALSE = 1 << 2
SKS_FLAG_USE_MACHINE_REFKEY = 1 << 3

DT_BOOT_SECURITY_DIR = Path("/proc/device-tree/chosen/aurora,boot-security")
DT_BOOT_SECURITY_PROPS = (
    ("apple,trusted-boot-policy-measurement", "dt_trusted_boot_policy_measurement.bin"),
    ("apple,lp-coih", "dt_lp_coih.bin"),
    ("apple,boot-manifest-hash", "dt_boot_manifest_hash.bin"),
)
DT_LOCAL_POLICY_GLOB = "/proc/device-tree/soc/sep@*/local-policy-manifest"

DUMMY_DIGEST = b"\x55" * 32
TAMPERED_D_IM4M = b"\x30\x0a\x16\x04IM4M\x02\x01\x00\x31\x00"


def _der_next(buf: bytes, off: int, end: int) -> Optional[Tuple[int, int, int, int]]:
    """Parse one DER TLV at buf[off:end] -> (tag, val_start, val_end, next_off)."""
    if off >= end:
        return None
    tag = buf[off]
    # Reject high-tag-number form here; we only inspect standard universal tags.
    if (tag & 0x1F) == 0x1F:
        return None
    pos = off + 1
    if pos >= end:
        return None
    first_len = buf[pos]
    pos += 1
    if first_len < 0x80:
        length = first_len
    elif first_len == 0x80:
        return None
    else:
        nbytes = first_len & 0x7F
        if nbytes > 4 or pos + nbytes > end:
            return None
        length = int.from_bytes(buf[pos : pos + nbytes], "big")
        pos += nbytes
    val_end = pos + length
    if val_end > end:
        return None
    return tag, pos, val_end, val_end


def classify_blob(raw: bytes) -> Dict[str, Any]:
    """Classify a returned SEP blob without any external dependencies."""
    if not raw:
        return {
            "format": "empty",
            "is_plaintext_header_v0": False,
            "is_ecies_v2": False,
        }

    outer = _der_next(raw, 0, len(raw))
    if outer is not None:
        tag, vstart, vend, next_off = outer
        if tag == 0x30 and next_off == len(raw):
            first = _der_next(raw, vstart, vend)
            if first is not None:
                ftag, fvstart, fvend, _ = first
                if ftag == 0x30:
                    inner = _der_next(raw, fvstart, fvend)
                    if (
                        inner is not None
                        and inner[0] == 0x02
                        and raw[inner[1] : inner[2]] == b"\x01"
                    ):
                        return {
                            "format": "plaintext_header_v0",
                            "is_plaintext_header_v0": True,
                            "is_ecies_v2": False,
                        }
                elif ftag == 0x02 and raw[fvstart:fvend] == b"\x02":
                    return {
                        "format": "ecies_v2",
                        "is_plaintext_header_v0": False,
                        "is_ecies_v2": True,
                    }
            return {
                "format": "der_sequence_other",
                "is_plaintext_header_v0": False,
                "is_ecies_v2": False,
            }

    if len(raw) in (65, 97) and raw[0] == 0x04:
        return {
            "format": "uncompressed_ec_point",
            "is_plaintext_header_v0": False,
            "is_ecies_v2": False,
        }

    return {
        "format": "raw",
        "is_plaintext_header_v0": False,
        "is_ecies_v2": False,
    }


def check_tbpm_and_nonce(
    raw: bytes, dt_tbpm: Optional[bytes], nonce: bytes
) -> Dict[str, Any]:
    """Check whether b\"tbpm\" + reversed(dt_tbpm) and caller nonce appear in raw."""
    res: Dict[str, Any] = {
        "nonce_found": bool(nonce) and (nonce in raw),
        "tbpm_tag_found": b"tbpm" in raw,
        "tbpm_matches_dt": None,
    }
    if dt_tbpm:
        expected_wire = b"tbpm" + dt_tbpm[::-1]
        res["tbpm_matches_dt"] = expected_wire in raw
        idx = raw.find(b"tbpm")
        if idx >= 0 and idx + 4 + len(dt_tbpm) <= len(raw):
            wire_val = raw[idx + 4 : idx + 4 + len(dt_tbpm)]
            res["tbpm_wire_reversed_hex"] = wire_val[::-1].hex()
    return res


def ioctl_info(fd: int) -> Dict[str, Any]:
    buf = bytearray(32)
    fcntl.ioctl(fd, INFO_CMD, buf, True)
    abi, sks_ready, pnon_avail, pnon_layout, pnon_rx, ks_kind, has_rk, _ = (
        struct.unpack("<8I", buf)
    )
    if ks_kind == 1:
        ks_name = "Variant5"
    elif ks_kind == 2:
        ks_name = "Sepos13"
    else:
        ks_name = f"unknown_{ks_kind}"
    return {
        "abi_version": abi,
        "sks_ready": bool(sks_ready),
        "pnon_available": bool(pnon_avail),
        "pnon_layout": f"{pnon_layout:#010x}",
        "pnon_receive_len": pnon_rx,
        "key_store_kind": ks_name,
        "machine_refkey_present": bool(has_rk),
    }


def ioctl_sks(
    fd: int,
    op: int,
    *,
    flags: int = 0,
    skt: int = 0,
    skg: int = 0,
    spka: int = 0,
    salt: bytes = b"",
    data: bytes = b"",
    reply_cap: int = 0x4000,
) -> Dict[str, Any]:
    salt_buf = (
        (ctypes.c_ubyte * len(salt))(*salt) if salt else (ctypes.c_ubyte * 1)()
    )
    data_buf = (
        (ctypes.c_ubyte * len(data))(*data) if data else (ctypes.c_ubyte * 1)()
    )
    reply_buf = (ctypes.c_ubyte * reply_cap)()
    arg = bytearray(
        struct.pack(
            "<6IQIIQQiiII",
            op,
            flags,
            skt,
            skg,
            spka,
            len(salt),
            ctypes.addressof(salt_buf) if salt else 0,
            len(data),
            reply_cap,
            ctypes.addressof(data_buf) if data else 0,
            ctypes.addressof(reply_buf),
            0,
            0,
            0,
            0,
        )
    )
    try:
        fcntl.ioctl(fd, SKS_CMD, arg, True)
    except OSError as e:
        return {
            "op": op,
            "errno": e.errno,
            "error": os.strerror(e.errno) if e.errno is not None else str(e),
        }
    mbox_status, op_status, resp_len, raw_body_len = struct.unpack_from(
        "<iiII", arg, 56
    )
    return {
        "op": op,
        "mbox_status": mbox_status,
        "op_status": op_status,
        "resp_len": resp_len,
        "raw_body_len": raw_body_len,
        "raw": bytes(reply_buf[:resp_len]),
    }


def read_host_metadata() -> Dict[str, Any]:
    meta: Dict[str, Any] = {
        "kernel_release": platform.release(),
        "machine": platform.machine(),
    }
    for name, path in (
        ("dt_model", Path("/proc/device-tree/model")),
        ("dt_compatible", Path("/proc/device-tree/compatible")),
    ):
        if path.exists():
            raw = path.read_bytes()
            parts = [
                p.decode("ascii", errors="replace")
                for p in raw.split(b"\x00")
                if p
            ]
            meta[name] = parts[0] if name == "dt_model" and len(parts) == 1 else parts
    return meta


def dump_dt_baseline(out_dir: Path) -> Tuple[Dict[str, Any], Optional[bytes]]:
    dt_base: Dict[str, Any] = {}
    dt_tbpm: Optional[bytes] = None
    for prop, out_name in DT_BOOT_SECURITY_PROPS:
        p = DT_BOOT_SECURITY_DIR / prop
        if p.exists():
            raw = p.read_bytes()
            (out_dir / out_name).write_bytes(raw)
            dt_base[prop] = {
                "file": out_name,
                "len": len(raw),
                "sha256": hashlib.sha256(raw).hexdigest(),
                "hex": raw.hex(),
            }
            if prop == "apple,trusted-boot-policy-measurement":
                dt_tbpm = raw
        else:
            dt_base[prop] = None

    lpol_matches = sorted(glob.glob(DT_LOCAL_POLICY_GLOB))
    if lpol_matches:
        lpol_path = Path(lpol_matches[0])
        lpol_raw = lpol_path.read_bytes()
        lpol_out = "dt_local_policy_manifest.bin"
        (out_dir / lpol_out).write_bytes(lpol_raw)
        dt_base["local_policy_manifest"] = {
            "source_path": str(lpol_path),
            "file": lpol_out,
            "len": len(lpol_raw),
            "sha256": hashlib.sha256(lpol_raw).hexdigest(),
        }
    else:
        dt_base["local_policy_manifest"] = None
    return dt_base, dt_tbpm


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Run strictly read-only cross-gen SEP hardware attestation sweep"
    )
    ap.add_argument(
        "--out-dir",
        type=Path,
        required=True,
        help="Directory to store raw .bin blobs, DT dumps, and report.json",
    )
    ap.add_argument(
        "--sep-dev",
        default=DEV_PATH,
        help=f"Path to read-only SEP probe chardev (default: {DEV_PATH})",
    )
    args = ap.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    nonce = secrets.token_bytes(32)

    dt_baseline, dt_tbpm = dump_dt_baseline(args.out_dir)
    report: Dict[str, Any] = {
        "host": read_host_metadata(),
        "sep_dev": args.sep_dev,
        "nonce_hex": nonce.hex(),
        "dt_baseline": dt_baseline,
        "info": None,
        "cases": {},
    }

    dak_raw_blobs: Dict[str, bytes] = {}
    fd = os.open(args.sep_dev, os.O_RDWR)
    try:
        info = ioctl_info(fd)
        report["info"] = info

        def run_case(name: str, *, check_binding: bool = False, **kwargs: Any) -> Dict[str, Any]:
            res = ioctl_sks(fd, **kwargs)
            raw = res.pop("raw", b"")
            if raw:
                out_file = f"{name}.bin"
                (args.out_dir / out_file).write_bytes(raw)
                res["file"] = out_file
                res["sha256"] = hashlib.sha256(raw).hexdigest()
                res["head_hex"] = raw[:32].hex()
                cls = classify_blob(raw)
                res.update(cls)
                if check_binding or cls["is_plaintext_header_v0"]:
                    res.update(check_tbpm_and_nonce(raw, dt_tbpm, nonce))
                if name in ("oska_dak_salt", "oska_dak_tampered_d"):
                    dak_raw_blobs[name] = raw
            else:
                res["format"] = "empty"
                res["is_plaintext_header_v0"] = False
                res["is_ecies_v2"] = False
            report["cases"][name] = res
            return res

        # 1. Public-key queries (oskgp)
        run_case("oskgp_sik_1_1", op=OP_OSKGP, skt=1, skg=1)
        run_case("oskgp_uik_2_2", op=OP_OSKGP, skt=2, skg=2)
        run_case("oskgp_oik_6_2", op=OP_OSKGP, skt=6, skg=2)
        run_case("oskgp_dak_9_2", op=OP_OSKGP, skt=9, skg=2)
        run_case("oskgp_sdak_10_2", op=OP_OSKGP, skt=10, skg=2)

        # 2. System-key attestation of cached machine ref-key (oska)
        run_case(
            "oska_dak_salt",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=9,
            skg=2,
            salt=nonce,
            check_binding=True,
        )
        run_case(
            "oska_dak_nosalt",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=9,
            skg=2,
        )
        run_case(
            "oska_dak_skni_true",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY | SKS_FLAG_SKNI_TRUE,
            skt=9,
            skg=2,
            salt=nonce,
        )
        run_case(
            "oska_dak_skni_false",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY | SKS_FLAG_SKNI_FALSE,
            skt=9,
            skg=2,
            salt=nonce,
        )
        run_case(
            "oska_dak_tampered_d",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=9,
            skg=2,
            salt=nonce,
            data=TAMPERED_D_IM4M,
            check_binding=True,
        )
        run_case(
            "oska_uik_salt",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=2,
            skg=2,
            salt=nonce,
        )
        run_case(
            "oska_uik_nosalt",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=2,
            skg=2,
        )
        run_case(
            "oska_uik_skni_true",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY | SKS_FLAG_SKNI_TRUE,
            skt=2,
            skg=2,
            salt=nonce,
        )
        run_case(
            "oska_uik_skni_false",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY | SKS_FLAG_SKNI_FALSE,
            skt=2,
            skg=2,
            salt=nonce,
        )
        run_case(
            "oska_uik_tampered_d",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=2,
            skg=2,
            salt=nonce,
            data=TAMPERED_D_IM4M,
        )
        run_case(
            "oska_sik_salt",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=1,
            skg=1,
            salt=nonce,
        )
        run_case(
            "oska_sdak_salt",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=10,
            skg=2,
            salt=nonce,
        )
        run_case(
            "oska_oik_salt",
            op=OP_OSKA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            skt=6,
            skg=2,
            salt=nonce,
        )

        # 3. Legacy SIK / self ref-key attestation (osa, oa)
        run_case(
            "osa_refkey_salt",
            op=OP_OSA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            salt=nonce,
        )
        run_case(
            "osa_refkey_nosalt",
            op=OP_OSA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
        )
        run_case(
            "oa_refkey_salt",
            op=OP_OA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
            salt=nonce,
        )
        run_case(
            "oa_refkey_nosalt",
            op=OP_OA,
            flags=SKS_FLAG_USE_MACHINE_REFKEY,
        )

        # 4. Negative signing-oracle check (osks with dummy 32-byte digest)
        run_case("osks_dak_9_2", op=OP_OSKS, skt=9, skg=2, data=DUMMY_DIGEST)
        run_case("osks_sdak_10_2", op=OP_OSKS, skt=10, skg=2, data=DUMMY_DIGEST)
        run_case("osks_uik_2_2", op=OP_OSKS, skt=2, skg=2, data=DUMMY_DIGEST)
        run_case("osks_sik_1_1", op=OP_OSKS, skt=1, skg=1, data=DUMMY_DIGEST)
        run_case("osks_oik_6_2", op=OP_OSKS, skt=6, skg=2, data=DUMMY_DIGEST)
    finally:
        os.close(fd)

    def _compact(case: Dict[str, Any]) -> Dict[str, Any]:
        if "errno" in case:
            return {"errno": case["errno"], "error": case["error"]}
        return {
            "mbox": case.get("mbox_status"),
            "op": case.get("op_status"),
            "len": case.get("resp_len", 0),
            "format": case.get("format"),
        }

    dak_checks: Dict[str, Any] = {}
    for key in ("oska_dak_salt", "oska_dak_tampered_d"):
        c = report["cases"].get(key, {})
        entry: Dict[str, Any] = {
            "status": _compact(c),
            "is_plaintext_header_v0": c.get("is_plaintext_header_v0", False),
            "is_ecies_v2": c.get("is_ecies_v2", False),
            "tbpm_tag_found": c.get("tbpm_tag_found", False),
            "tbpm_matches_dt": c.get("tbpm_matches_dt"),
            "nonce_found": c.get("nonce_found", False),
        }
        if key == "oska_dak_tampered_d" and key in dak_raw_blobs:
            entry["tampered_d_absent"] = TAMPERED_D_IM4M not in dak_raw_blobs[key]
        dak_checks[key] = entry

    summary: Dict[str, Any] = {
        "host": report["host"],
        "info": report["info"],
        "dt_tbpm_len": len(dt_tbpm) if dt_tbpm is not None else 0,
        "dt_local_policy_len": (
            dt_baseline["local_policy_manifest"]["len"]
            if dt_baseline.get("local_policy_manifest")
            else 0
        ),
        "oskgp": {
            k: _compact(v)
            for k, v in report["cases"].items()
            if k.startswith("oskgp_")
        },
        "oska": {
            k: _compact(v)
            for k, v in report["cases"].items()
            if k.startswith("oska_")
        },
        "osa_oa": {
            k: _compact(v)
            for k, v in report["cases"].items()
            if k.startswith(("osa_", "oa_"))
        },
        "osks_negative": {
            k: {
                **_compact(v),
                "refused": (
                    v.get("errno") is not None
                    or v.get("mbox_status", 0) != 0
                    or v.get("op_status", 0) != 0
                )
                and v.get("resp_len", 0) == 0,
            }
            for k, v in report["cases"].items()
            if k.startswith("osks_")
        },
        "dak_checks": dak_checks,
        "report_path": str(args.out_dir / "report.json"),
    }
    report["summary"] = summary

    out_json = args.out_dir / "report.json"
    out_json.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
