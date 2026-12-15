#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate the CSOT 0x0e6f:0x1615 display override plist and patch its EDID monitor name.

Stage 1 tool: pure CPU, stdlib only. Nothing in this file reads or writes the live
`/Library`, `/System/Library` or ColorSync paths unless the operator explicitly passes a
destination root as an argument.

The internal 16" panel (2560x1600, 120 Hz eDP) identifies as vendor 0x0e6f (3695), product
0x1615 (5653). Its EDID carries the physical size 344x215 mm in its detailed timing
descriptors (bytes 21/22 also say 34x22 cm), but it uses a 0xFE "ASCII string" descriptor
for the panel model ("MNG007DA1-J") instead of the 0xFC "Monitor Name" descriptor that
macOS uses for the display name. Without a display override and with no monitor-name
descriptor, ColorSync names the generated profile "Unknown Display".

macOS display overrides live under:

    <root>/DisplayVendorID-<vendor-id-in-lowercase-hex>/DisplayProductID-<product-id-in-lowercase-hex>

and use decimal integer values in the plist (verified against the native overrides in
/System/Library/Displays/Contents/Resources/Overrides and the existing
/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-756e6b6e/DisplayProductID-717):

    DisplayVendorID            3695        (0x0e6f)
    DisplayProductID           5653        (0x1615)
    DisplayHorizontalImageSize 344         (millimetres)
    DisplayVerticalImageSize   215         (millimetres)
    DisplayProductName         "Built-in Retina Display" (configurable)

`IODisplayPrefsKey` is a runtime IODisplay property, not an override key; ColorSync derives
the profile name from DisplayProductName (and/or the EDID 0xFC name).

Subcommands:
  override        write the override plist into a destination root (never a live path unless asked)
  inspect-edid    print a JSON summary of a 128-byte EDID base block
  patch-edid      convert a 0xFE name descriptor to 0xFC (or fill an unused 0x10 dummy slot),
                  recalculate the base-block checksum, and verify invariant bytes are untouched
  verify-override validate a generated override plist (schema and optional plutil lint)
"""

from __future__ import annotations

import argparse
import json
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

EDID_HEADER = bytes([0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00])
EDID_BASE_LEN = 128
DESCRIPTOR_BASE = 54
DESCRIPTOR_SIZE = 18
DESCRIPTOR_COUNT = 4

DEFAULT_VENDOR_ID = 0x0E6F          # 3695, CSOT (PNP "CSO" in this EDID)
DEFAULT_PRODUCT_ID = 0x1615         # 5653
DEFAULT_WIDTH_MM = 344
DEFAULT_HEIGHT_MM = 215
DEFAULT_PRODUCT_NAME = "Built-in Retina Display"


class EdidError(ValueError):
    """Raised when an EDID or override cannot be parsed/patched safely."""


def vendor_dir_name(vendor_id: int) -> str:
    return f"DisplayVendorID-{vendor_id:x}"


def product_file_name(product_id: int) -> str:
    return f"DisplayProductID-{product_id:x}"


def override_relative_path(vendor_id: int, product_id: int) -> Path:
    return Path(vendor_dir_name(vendor_id)) / product_file_name(product_id)


def _validate_int(name: str, value: Any, low: int, high: int) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ValueError(f"{name} must be an integer")
    if not low <= value <= high:
        raise ValueError(f"{name} out of range [{low}, {high}]: {value}")
    return value


def build_override_dict(vendor_id: int, product_id: int, width_mm: int, height_mm: int,
                        product_name: str) -> Dict[str, Any]:
    vendor_id = _validate_int("vendor_id", vendor_id, 1, 0xFFFF)
    product_id = _validate_int("product_id", product_id, 0, 0xFFFF)
    width_mm = _validate_int("width_mm", width_mm, 1, 16383)
    height_mm = _validate_int("height_mm", height_mm, 1, 16383)
    if not isinstance(product_name, str) or not product_name.strip():
        raise ValueError("product_name must be a non-empty string")
    if any(c in product_name for c in "\r\n\t"):
        raise ValueError("product_name must not contain control whitespace")
    return {
        "DisplayHorizontalImageSize": width_mm,
        "DisplayProductID": product_id,
        "DisplayProductName": product_name,
        "DisplayVendorID": vendor_id,
        "DisplayVerticalImageSize": height_mm,
    }


def write_override(dest_root: Path, vendor_id: int, product_id: int, width_mm: int,
                   height_mm: int, product_name: str) -> Path:
    data = build_override_dict(vendor_id, product_id, width_mm, height_mm, product_name)
    path = Path(dest_root) / override_relative_path(vendor_id, product_id)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_XML, sort_keys=True))
    return path


def plutil_lint(path: Path) -> Tuple[bool, str]:
    plutil = shutil.which("plutil")
    if not plutil:
        return True, "plutil not found; skipped"
    proc = subprocess.run([plutil, "-lint", str(path)], capture_output=True, text=True)
    output = (proc.stdout + proc.stderr).strip()
    return proc.returncode == 0, output


def verify_override_file(path: Path, lint: bool = False) -> Dict[str, Any]:
    raw = Path(path).read_bytes()
    data = plistlib.loads(raw)
    if not isinstance(data, dict):
        raise ValueError("override plist root must be a dictionary")
    required = ("DisplayVendorID", "DisplayProductID", "DisplayHorizontalImageSize",
                "DisplayVerticalImageSize", "DisplayProductName")
    missing = [k for k in required if k not in data]
    if missing:
        raise ValueError(f"override plist missing keys: {missing}")
    expected = build_override_dict(data["DisplayVendorID"], data["DisplayProductID"],
                                   data["DisplayHorizontalImageSize"],
                                   data["DisplayVerticalImageSize"], data["DisplayProductName"])
    if data != expected:
        extra = sorted(set(data) - set(expected))
        raise ValueError(f"override plist has unexpected keys or values: {extra}")
    rel = override_relative_path(data["DisplayVendorID"], data["DisplayProductID"])
    if Path(path).name != rel.name or Path(path).parent.name != rel.parent.name:
        raise ValueError(f"override filename does not match vendor/product IDs: expected {rel}")
    report: Dict[str, Any] = {"ok": True, "path": str(path), "data": data}
    if lint:
        ok, output = plutil_lint(Path(path))
        report["plutil_lint_ok"] = ok
        report["plutil_lint_output"] = output
        if not ok:
            raise ValueError(f"plutil -lint failed: {output}")
    return report


def _decode_pnp_vendor(vendor_id: int) -> str:
    letters = []
    for shift in (10, 5, 0):
        code = (vendor_id >> shift) & 0x1F
        if 1 <= code <= 26:
            letters.append(chr(ord("A") + code - 1))
        else:
            letters.append("?")
    return "".join(letters)


def _decode_text(raw: bytes) -> str:
    payload = raw.split(b"\n", 1)[0].rstrip(b" \x00")
    try:
        return payload.decode("ascii")
    except UnicodeDecodeError:
        return payload.decode("latin-1")


def _parse_dtd(slot: bytes) -> Optional[Dict[str, Any]]:
    pixel_clock_khz = (slot[0] | (slot[1] << 8)) * 10
    if not pixel_clock_khz:
        return None
    h_active = slot[2] | ((slot[4] & 0xF0) << 4)
    h_blank = slot[3] | ((slot[4] & 0x0F) << 8)
    v_active = slot[5] | ((slot[7] & 0xF0) << 4)
    v_blank = slot[6] | ((slot[7] & 0x0F) << 8)
    h_sync_offset = slot[8] | (((slot[11] >> 6) & 0x03) << 8)
    h_sync_width = slot[9] | (((slot[11] >> 4) & 0x03) << 8)
    v_sync_offset = (slot[10] >> 4) | (((slot[11] >> 2) & 0x03) << 4)
    v_sync_width = (slot[10] & 0x0F) | ((slot[11] & 0x03) << 4)
    h_size_mm = slot[12] | ((slot[14] & 0xF0) << 4)
    v_size_mm = slot[13] | ((slot[14] & 0x0F) << 8)
    h_total = h_active + h_blank
    v_total = v_active + v_blank
    refresh_milli_hz = (pixel_clock_khz * 1000000) // (h_total * v_total) if h_total and v_total else 0
    return {
        "pixel_clock_khz": pixel_clock_khz,
        "h_active": h_active, "h_blank": h_blank, "h_total": h_total,
        "v_active": v_active, "v_blank": v_blank, "v_total": v_total,
        "h_sync_offset": h_sync_offset, "h_sync_width": h_sync_width,
        "v_sync_offset": v_sync_offset, "v_sync_width": v_sync_width,
        "width_mm": h_size_mm, "height_mm": v_size_mm,
        "refresh_milli_hz": refresh_milli_hz,
    }


def _parse_descriptor(slot: bytes) -> Dict[str, Any]:
    dtd = _parse_dtd(slot)
    if dtd is not None:
        return {"kind": "dtd", "dtd": dtd}
    if slot[0] == 0 and slot[1] == 0 and slot[2] == 0 and slot[4] == 0:
        tag = slot[3]
        payload = slot[5:18]
        if tag == 0xFC:
            return {"kind": "monitor-name", "tag": tag, "text": _decode_text(payload)}
        if tag == 0xFE:
            return {"kind": "panel-model", "tag": tag, "text": _decode_text(payload)}
        if tag == 0xFF:
            return {"kind": "serial", "tag": tag, "text": _decode_text(payload)}
        if tag == 0xFD:
            max_pixel_clock_mhz = None if payload[4] == 0xFF else payload[4] * 10
            return {
                "kind": "range-limits", "tag": tag,
                "min_vertical_hz": payload[0], "max_vertical_hz": payload[1],
                "min_horizontal_khz": payload[2], "max_horizontal_khz": payload[3],
                "max_pixel_clock_mhz": max_pixel_clock_mhz,
                "extended_timing_info": payload[5],
            }
        if tag == 0x10:
            return {"kind": "dummy", "tag": tag, "empty": all(b in (0x00, 0x20) for b in payload)}
        return {"kind": "monitor-descriptor", "tag": tag}
    return {"kind": "malformed"}


def _check_checksum(block: bytes) -> bool:
    return len(block) >= EDID_BASE_LEN and (sum(block[:EDID_BASE_LEN]) & 0xFF) == 0


def inspect_edid(edid: bytes) -> Dict[str, Any]:
    if len(edid) < EDID_BASE_LEN:
        raise EdidError(f"EDID base block must be at least 128 bytes (got {len(edid)})")
    if edid[:8] != EDID_HEADER:
        raise EdidError("EDID header mismatch")
    if not _check_checksum(edid):
        raise EdidError("EDID base-block checksum invalid")
    extension_count = edid[126]
    expected_len = (1 + extension_count) * 128
    if len(edid) < expected_len:
        raise EdidError(f"EDID declares {extension_count} extension block(s), need {expected_len} bytes")
    descriptors: List[Dict[str, Any]] = []
    for i in range(DESCRIPTOR_COUNT):
        start = DESCRIPTOR_BASE + i * DESCRIPTOR_SIZE
        desc = _parse_descriptor(edid[start:start + DESCRIPTOR_SIZE])
        desc["slot"] = i
        descriptors.append(desc)
    dtds = [d["dtd"] for d in descriptors if d["kind"] == "dtd"]
    width_mm = 0
    height_mm = 0
    for dtd in dtds:
        if dtd["width_mm"] and dtd["height_mm"]:
            width_mm = dtd["width_mm"]
            height_mm = dtd["height_mm"]
            break
    if not (width_mm and height_mm) and edid[21] and edid[22]:
        width_mm = edid[21] * 10
        height_mm = edid[22] * 10
    vendor_id = (edid[8] << 8) | edid[9]
    product_id = edid[10] | (edid[11] << 8)
    monitor_names = [d["text"] for d in descriptors if d["kind"] == "monitor-name"]
    panel_models = [d["text"] for d in descriptors if d["kind"] == "panel-model"]
    ranges = [d for d in descriptors if d["kind"] == "range-limits"]
    return {
        "length": len(edid),
        "vendor_id": vendor_id,
        "vendor_id_hex": f"0x{vendor_id:04x}",
        "vendor_pnp": _decode_pnp_vendor(vendor_id),
        "product_id": product_id,
        "product_id_hex": f"0x{product_id:04x}",
        "edid_version": f"{edid[18]}.{edid[19]}",
        "size_cm": {"width": edid[21], "height": edid[22]},
        "width_mm": width_mm,
        "height_mm": height_mm,
        "chromaticity_hex": edid[25:35].hex(),
        "descriptors": descriptors,
        "dtd_count": len(dtds),
        "dtds": dtds,
        "monitor_names": monitor_names,
        "panel_models": panel_models,
        "range_limits": ranges,
        "extension_count": extension_count,
        "base_checksum": edid[127],
        "checksum_ok": True,
    }


def _encode_monitor_name(name: str) -> bytes:
    if not isinstance(name, str) or not name:
        raise EdidError("monitor name must be a non-empty string")
    if any(c in name for c in "\r\n\t"):
        raise EdidError("monitor name must not contain control whitespace")
    try:
        raw = name.encode("ascii")
    except UnicodeEncodeError as exc:
        raise EdidError("monitor name must be ASCII") from exc
    if len(raw) > 13:
        raise EdidError("monitor name must fit in 13 EDID bytes")
    if len(raw) < 13:
        raw += b"\n" + b" " * (12 - len(raw))
    return raw


def _is_monitor_descriptor(slot: bytes) -> bool:
    return slot[0] == 0 and slot[1] == 0 and slot[2] == 0 and slot[4] == 0


def verify_edid_patch(before: bytes, after: bytes) -> Dict[str, Any]:
    """Verify that an EDID patch changed only a monitor-name descriptor and checksum.

    Invariants checked bit-for-bit:
      * header, manufacturer/product/serial/date/version/video-input fields
      * physical size (bytes 21..22) and gamma/features
      * chromaticity (bytes 25..34)
      * established/standard timings (bytes 35..53)
      * every DTD (pixel-clock slots) and every range-limits (0xFD) descriptor
      * extension count (byte 126) and every extension block
    The only allowed differences are the target monitor descriptor slot and base checksum byte 127.
    """
    if len(before) != len(after):
        raise EdidError("patched EDID length changed")
    if len(before) < EDID_BASE_LEN:
        raise EdidError("EDID too short")
    if before[:8] != EDID_HEADER or after[:8] != EDID_HEADER:
        raise EdidError("EDID header mismatch")
    invariant_ranges = [
        ("header", 0, 8),
        ("ids_and_serial", 8, 16),
        ("date_version_input", 16, 21),
        ("physical_size", 21, 23),
        ("gamma_features", 23, 25),
        ("chromaticity", 25, 35),
        ("established_timings", 35, 38),
        ("standard_timings", 38, 54),
        ("extension_count", 126, 127),
    ]
    invariants: Dict[str, bool] = {}
    for name, start, end in invariant_ranges:
        invariants[name] = before[start:end] == after[start:end]
    invariants["extensions"] = before[128:] == after[128:]
    changed_slots = []
    for i in range(DESCRIPTOR_COUNT):
        start = DESCRIPTOR_BASE + i * DESCRIPTOR_SIZE
        if before[start:start + DESCRIPTOR_SIZE] != after[start:start + DESCRIPTOR_SIZE]:
            changed_slots.append(i)
    dtd_unchanged = True
    range_unchanged = True
    for i in range(DESCRIPTOR_COUNT):
        start = DESCRIPTOR_BASE + i * DESCRIPTOR_SIZE
        b = before[start:start + DESCRIPTOR_SIZE]
        a = after[start:start + DESCRIPTOR_SIZE]
        if _parse_dtd(b) is not None:
            if b != a:
                dtd_unchanged = False
        if _is_monitor_descriptor(b) and b[3] == 0xFD and b != a:
            range_unchanged = False
    invariants["dtds"] = dtd_unchanged
    invariants["range_limits"] = range_unchanged
    valid_change = True
    if changed_slots:
        if len(changed_slots) != 1:
            valid_change = False
        else:
            slot = changed_slots[0]
            start = DESCRIPTOR_BASE + slot * DESCRIPTOR_SIZE
            b = before[start:start + DESCRIPTOR_SIZE]
            a = after[start:start + DESCRIPTOR_SIZE]
            if not (_is_monitor_descriptor(a) and a[3] == 0xFC):
                valid_change = False
            if not (_is_monitor_descriptor(b) and b[3] in (0xFE, 0xFC, 0x10)):
                valid_change = False
    checksum_recomputed = after[127] == ((-sum(after[:127])) & 0xFF)
    checksum_changed = before[127] != after[127]
    ok = all(invariants.values()) and valid_change and checksum_recomputed and \
        (before == after or checksum_changed)
    report = {
        "ok": ok,
        "changed": before != after,
        "changed_slots": changed_slots,
        "invariants": invariants,
        "valid_change": valid_change,
        "checksum_ok": _check_checksum(after),
        "checksum_recomputed": checksum_recomputed,
        "before_checksum": before[127],
        "after_checksum": after[127],
    }
    return report


def patch_edid_monitor_name(edid: bytes, name: Optional[str] = None) -> Tuple[bytes, Dict[str, Any]]:
    info = inspect_edid(edid)
    del info
    data = bytearray(edid)
    fe_slots: List[int] = []
    fc_slots: List[int] = []
    dummy_slots: List[int] = []
    for i in range(DESCRIPTOR_COUNT):
        start = DESCRIPTOR_BASE + i * DESCRIPTOR_SIZE
        slot = bytes(data[start:start + DESCRIPTOR_SIZE])
        if _parse_dtd(slot) is not None:
            continue
        if not _is_monitor_descriptor(slot):
            continue
        tag = slot[3]
        if tag == 0xFE:
            fe_slots.append(i)
        elif tag == 0xFC:
            fc_slots.append(i)
        elif tag == 0x10:
            payload = slot[5:18]
            if all(b in (0x00, 0x20) for b in payload):
                dummy_slots.append(i)
    action: str
    target: Optional[int] = None
    if fe_slots:
        target = fe_slots[0]
        start = DESCRIPTOR_BASE + target * DESCRIPTOR_SIZE
        old_slot = bytes(data[start:start + DESCRIPTOR_SIZE])
        if name is None:
            payload = old_slot[5:18]
        else:
            payload = _encode_monitor_name(name)
        new_slot = bytes([0x00, 0x00, 0x00, 0xFC, 0x00]) + payload
        data[start:start + DESCRIPTOR_SIZE] = new_slot
        action = "converted-0xfe-to-0xfc"
    elif fc_slots:
        target = fc_slots[0]
        start = DESCRIPTOR_BASE + target * DESCRIPTOR_SIZE
        old_slot = bytes(data[start:start + DESCRIPTOR_SIZE])
        if name is None:
            return bytes(data), {
                "ok": True, "changed": False, "action": "already-monitor-name",
                "slot": target, "text": _decode_text(old_slot[5:18]),
                "verification": verify_edid_patch(edid, bytes(data)),
            }
        new_slot = bytes([0x00, 0x00, 0x00, 0xFC, 0x00]) + _encode_monitor_name(name)
        data[start:start + DESCRIPTOR_SIZE] = new_slot
        action = "rewrote-existing-0xfc"
    elif dummy_slots:
        if name is None:
            raise EdidError("no 0xFE panel-model descriptor; pass --name to populate a 0xFC dummy slot")
        target = dummy_slots[0]
        start = DESCRIPTOR_BASE + target * DESCRIPTOR_SIZE
        data[start:start + DESCRIPTOR_SIZE] = bytes([0x00, 0x00, 0x00, 0xFC, 0x00]) + _encode_monitor_name(name)
        action = "added-0xfc-in-dummy-slot"
    else:
        raise EdidError("no 0xFE panel-model descriptor and no unused 0x10 dummy slot to hold a 0xFC name")
    # Recalculate the base-block checksum.
    data[127] = (-sum(data[:127])) & 0xFF
    patched = bytes(data)
    verification = verify_edid_patch(edid, patched)
    if not verification["ok"]:
        raise EdidError(f"EDID patch invariant verification failed: {verification}")
    result_info = inspect_edid(patched)
    report = {
        "ok": True,
        "changed": patched != edid,
        "action": action,
        "slot": target,
        "monitor_names": result_info["monitor_names"],
        "panel_models": result_info["panel_models"],
        "verification": verification,
    }
    return patched, report


def _read_edid_file(path: Path) -> bytes:
    raw = Path(path).read_bytes()
    stripped = raw.strip()
    if stripped and all(c in b"0123456789abcdefABCDEFxyzXYZ,\n\r\t " for c in stripped):
        text = stripped.replace(b",", b" ").decode("ascii")
        tokens = text.split()
        if all(len(t) % 2 == 0 and all(c in "0123456789abcdefABCDEF" for c in t) for t in tokens):
            try:
                return bytes.fromhex("".join(tokens))
            except ValueError:
                pass
    return raw


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    p_override = sub.add_parser("override", help="write the display override plist")
    p_override.add_argument("--dest", required=True, type=Path,
                            help="destination override root (e.g. /Library/Displays/Contents/Resources/Overrides)")
    p_override.add_argument("--edid", type=Path, help="optional base EDID used to validate defaults/fields")
    p_override.add_argument("--vendor-id", type=lambda s: int(s, 0))
    p_override.add_argument("--product-id", type=lambda s: int(s, 0))
    p_override.add_argument("--width-mm", type=int)
    p_override.add_argument("--height-mm", type=int)
    p_override.add_argument("--product-name", default=DEFAULT_PRODUCT_NAME)
    p_override.add_argument("--lint", action="store_true", help="run plutil -lint on the written file")

    p_inspect = sub.add_parser("inspect-edid", help="print a JSON summary of an EDID base block")
    p_inspect.add_argument("--edid", required=True, type=Path)

    p_patch = sub.add_parser("patch-edid", help="convert 0xFE to 0xFC (or use a 0x10 dummy slot)")
    p_patch.add_argument("--in", dest="input", required=True, type=Path)
    p_patch.add_argument("--out", required=True, type=Path)
    p_patch.add_argument("--name", default=None, help="monitor name (default: preserve existing text)")

    p_verify = sub.add_parser("verify-override", help="validate a generated override plist")
    p_verify.add_argument("--path", required=True, type=Path)
    p_verify.add_argument("--lint", action="store_true")

    args = parser.parse_args(argv)
    try:
        if args.command == "override":
            vendor_id = args.vendor_id
            product_id = args.product_id
            width_mm = args.width_mm
            height_mm = args.height_mm
            if args.edid:
                info = inspect_edid(_read_edid_file(args.edid))
                vendor_id = info["vendor_id"] if vendor_id is None else vendor_id
                product_id = info["product_id"] if product_id is None else product_id
                width_mm = info["width_mm"] if width_mm is None else width_mm
                height_mm = info["height_mm"] if height_mm is None else height_mm
            if vendor_id is None:
                vendor_id = DEFAULT_VENDOR_ID
            if product_id is None:
                product_id = DEFAULT_PRODUCT_ID
            if width_mm is None:
                width_mm = DEFAULT_WIDTH_MM
            if height_mm is None:
                height_mm = DEFAULT_HEIGHT_MM
            path = write_override(args.dest, vendor_id, product_id, width_mm, height_mm,
                                  args.product_name)
            report = verify_override_file(path, lint=args.lint)
            print(json.dumps(report, indent=2, sort_keys=True))
            return 0
        if args.command == "inspect-edid":
            print(json.dumps(inspect_edid(_read_edid_file(args.edid)), indent=2, sort_keys=True))
            return 0
        if args.command == "patch-edid":
            before = _read_edid_file(args.input)
            patched, report = patch_edid_monitor_name(before, args.name)
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_bytes(patched)
            print(json.dumps(report, indent=2, sort_keys=True))
            return 0
        if args.command == "verify-override":
            print(json.dumps(verify_override_file(args.path, lint=args.lint), indent=2, sort_keys=True))
            return 0
    except (EdidError, ValueError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
