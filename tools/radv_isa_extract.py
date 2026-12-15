#!/usr/bin/env python3
"""radv_isa_extract.py -- offline gfx1103 Wave32 ISA + hardware-config parser.

SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

Stage 1C. The native compute PM4 backend needs three things for a kernel it did
not write itself: the exact machine code, the exact COMPUTE_PGM_RSRC1/2/3 words
the compiler chose, and the user-SGPR ABI the shader expects. Hand-assembling
GFX11 is not acceptable -- a wrong opcode is a GPU hang on the panel driving the
live display.

This tool is the *parser* half. `tools/radv_isa_extract.c` is the *producer*
half: it asks the project's own live RADV/ACO compiler to compile a SPIR-V
module and writes out the driver's serialized VkPipelineCache blob plus the
driver's own VK_KHR_pipeline_executable_properties statistics. Neither half
submits GPU work: vkCreateComputePipelines runs ACO on the CPU, and no queue is
created and no BO is allocated.

This half is pure byte parsing and needs no GPU, no Vulkan and no IOKit, so it
is unit-testable offline against a synthetic cache. It walks the exact layout
Mesa writes:

  vk_pipeline_cache.c   header (32 bytes) | count | per object:
                          int32 type, uint32 key_size, uint32 data_size,
                          key[key_size], pad to 8, data[data_size]
  radv_pipeline_cache.c the shader object's data is a
                          struct radv_shader_binary_legacy
  radv_shader.c         whose data[] is stats | code | symbols | ir | disasm |
                          debug_info, in that order

Every parsed field is cross-checked against the driver's own statistics
("Code size", "SGPRs", "VGPRs", "LDS size", subgroupSize). A parse that
disagrees is a hard failure, never a warning: a silently mis-parsed ISA is
exactly the class of bug that hung Stage 1B.

Usage:
  tools/radv_isa_extract.py --cache kernel.cache --stats kernel.stats.json \
      [--json out.json] [--emit-header out.h --symbol name]
  tools/radv_isa_extract.py --selftest

Exit codes: 0 extracted and self-consistent; 2 usage; 5 cache parse failed;
6 cache disagrees with the driver's statistics.
"""

import argparse
import json
import os
import struct
import sys

# ---- constants verified against Mesa main -------------------------------------------------------

CACHE_HEADER_SIZE = 32
CACHE_HEADER_VERSION_ONE = 1
BLOB_ALIGN = 8          # VK_PIPELINE_CACHE_BLOB_ALIGN, applied before an object's data
HEADER_ALIGN = 4        # object headers resume on a dword boundary (measured on this build's blobs)
VK_PIPELINE_CACHE_HEADER_MAGIC = 0x1002      # vendor_id, AMD

# struct radv_shader_binary_legacy: base { uint32 type; ac_shader_config config;
# radv_shader_info info; uint32 total_size; } then data[0].
BIN_TYPE_LEGACY = 0

# struct ac_shader_config (src/amd/common/ac_binary.h): 4-byte fields, then two bools, then rsrc1..3.
CFG = {
    "num_sgprs": 0x04,
    "num_vgprs": 0x08,
    "num_shared_vgprs": 0x0C,
    "spilled_sgprs": 0x10,
    "spilled_vgprs": 0x14,
    "lds_size": 0x18,
    "spi_ps_input_ena": 0x1C,
    "spi_ps_input_addr": 0x20,
    "float_mode": 0x24,
    "scratch_bytes_per_wave": 0x28,
}
CFG_WGP_MODE = 0x2C
CFG_MEM_ORDERED = 0x2D
CFG_RSRC1 = 0x30
CFG_RSRC2 = 0x34
CFG_RSRC3 = 0x38

S_END_PGM = 0xBFB00000          # GFX11 s_endpgm, the ISA terminator
S_NOP = 0xBF9F0000              # GFX11 s_nop 0, ACO's padding word

RSRC2_USER_SGPR_SHIFT = 1
RSRC2_TGID_X_EN = 1 << 7
RSRC2_TGID_Y_EN = 1 << 8
RSRC2_TGID_Z_EN = 1 << 9
RSRC2_TG_SIZE_EN = 1 << 10
RSRC2_LDS_SIZE_SHIFT = 15
RSRC1_VGPRS_MASK = 0x3F
RSRC1_DX10_CLAMP = 1 << 21
RSRC1_WGP_MODE = 1 << 29
RSRC3_INST_PREF_SHIFT = 4

# ---- Stage 2C: the descriptor-set ABI -----------------------------------------------------------
#
# `struct radv_shader_info` carries a `radv_userdata_locations` whose first member is
# `radv_userdata_info descriptor_sets[MAX_SETS]`, MAX_SETS == 8, each entry
# `{ int8 sgpr_idx; uint8 num_sgprs; }`. Measured on this build: the three kernels' blobs differ only
# at 0x70 for set 0 --
#
#   vecadd_u32        0x70: ff 00   sgpr_idx -1, num_sgprs 0   (no descriptor set: push-constant BDA)
#   wave32_reduce_u32 0x70: ff 00   sgpr_idx -1, num_sgprs 0
#   vecadd_set0_u32   0x70: 00 01   sgpr_idx  0, num_sgprs 1   (set 0 in user SGPR 0, ONE 32-bit word)
#
# `num_sgprs == 1` is the load-bearing fact. RADV's 32-bit descriptor-pointer mode passes only the LOW
# half of the descriptor-set address in user data and the shader rebuilds the high half itself, which is
# why vecadd_set0_u32's ISA carries `s_movk_i32 s1, 0x8000` (0xB0018000) and then
# `s_load_dwordx8 s[8-15], s[0-1], 0`: the set address is (0xFFFF8000 << 32) | user_data_0.
# `num_sgprs == 2` would be a full 64-bit pointer and needs no high-window placement.
USERDATA_LOCATIONS_OFFSET = 0x70
USERDATA_MAX_SETS = 8
DESC_PTR_32BIT_HIGH = 0xFFFF8000      # the high half the shader materialises in 32-bit pointer mode
S_MOVK_I32_0x8000 = 0xB0018000        # s_movk_i32 sN, 0x8000 -- the instruction that proves it


class ExtractError(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code


# ---- VkPipelineCache walk ------------------------------------------------------------------------

def parse_cache(cache_bytes):
    """Walk a VkPipelineCache blob and return its header and objects."""
    if len(cache_bytes) < CACHE_HEADER_SIZE + 4:
        raise ExtractError(5, "cache is %d bytes, too small for a header" % len(cache_bytes))
    header_size, header_version, vendor, device = struct.unpack_from("<IIII", cache_bytes, 0)
    if header_size != CACHE_HEADER_SIZE:
        raise ExtractError(5, "cache header_size is %d, expected %d" % (header_size, CACHE_HEADER_SIZE))
    if header_version != CACHE_HEADER_VERSION_ONE:
        raise ExtractError(5, "cache header_version is %d, expected 1" % header_version)
    if vendor != VK_PIPELINE_CACHE_HEADER_MAGIC:
        raise ExtractError(5, "cache vendor is 0x%04X, expected AMD 0x1002" % vendor)

    count = struct.unpack_from("<I", cache_bytes, 32)[0]
    entries = []
    off = 36
    for index in range(count):
        if off + 12 > len(cache_bytes):
            raise ExtractError(5, "cache truncated at entry %d header (offset %d)" % (index, off))
        etype, key_size, data_size = struct.unpack_from("<iII", cache_bytes, off)
        if key_size < 0 or key_size > 4096:
            raise ExtractError(5, "entry %d key_size %d is implausible" % (index, key_size))
        key_at = off + 12
        if key_at + key_size > len(cache_bytes):
            raise ExtractError(5, "cache truncated in entry %d key" % index)
        key = cache_bytes[key_at:key_at + key_size]
        # The object's data is 8-byte aligned. This is the only alignment the writer applies to the
        # payload; the *next* object's header follows the data on a dword boundary.
        data_at = (key_at + key_size + BLOB_ALIGN - 1) & ~(BLOB_ALIGN - 1)
        if data_at + data_size > len(cache_bytes):
            raise ExtractError(5, "cache truncated in entry %d data (needs %d, have %d)"
                               % (index, data_size, len(cache_bytes) - data_at))
        entries.append({
            "index": index,
            "type": etype,
            "key": key,
            "data": cache_bytes[data_at:data_at + data_size],
            "data_offset": data_at,
        })
        off = data_at + data_size
        # A following object's header resumes on a dword boundary; the last object is not padded.
        if index + 1 < count:
            off = (off + HEADER_ALIGN - 1) & ~(HEADER_ALIGN - 1)
    # The walk is self-checking: the declared count must have consumed the blob, give or take the
    # final object's alignment slack. A drift here is what a wrong alignment rule looks like.
    trailing = len(cache_bytes) - off
    return {
        "header_size": header_size,
        "header_version": header_version,
        "vendor_id": vendor,
        "device_id": device,
        "uuid": cache_bytes[16:32],
        "declared_count": count,
        "entries": entries,
        "trailing_bytes": trailing,
        "walk_clean": 0 <= trailing <= HEADER_ALIGN,
    }


# ---- radv_shader_binary_legacy -------------------------------------------------------------------

def _find_isa(blob):
    """Locate the code section by structure, not by a fixed offset.

    `struct radv_shader_binary_legacy` ends with a run of uint32 size fields and
    then `data[]`, and `radv_shader_binary_get_layout` places `code` at
    `data + stats_size`. In the blobs this project's RADV build writes,
    stats_size is 0 and the six size words sit immediately before the code:

        +0x00 code_size   +0x04 exec_size   +0x08 ir_size
        +0x0C disasm_size +0x10 ...         +0x14 ...
        +0x18 data[] == code[]

    Rather than trust that offset, the code section is located by the property
    that makes it the code section: it is the dword run that ends in s_endpgm
    and whose length is the exec_size declared 0x14 bytes before its start. The
    three independent size words that follow must also be self-consistent with
    the blob length, so a chance dword pair cannot masquerade as the header.
    """
    last = -1
    pos = 0
    while True:
        found = blob.find(struct.pack("<I", S_END_PGM), pos)
        if found < 0:
            break
        last = found
        pos = found + 4
    if last < 0:
        return None
    end = last + 4

    for size_at in range(0x40, min(len(blob) - 0x18, 0x2000), 4):
        code_size, exec_size, ir_size, disasm_size = struct.unpack_from("<IIII", blob, size_at)
        code_start = size_at + 0x18
        if exec_size != end - code_start:
            continue
        if code_size < exec_size or code_size > exec_size + 0x400:
            continue
        # The IR and disassembly follow the code, so their combined size must fit the blob.
        if ir_size > 0x200000 or disasm_size > 0x200000:
            continue
        if code_start + exec_size + ir_size + disasm_size > len(blob):
            continue
        return {
            "code_size": code_size,
            "exec_size": exec_size,
            "code_start": code_start,
            "ir_size": ir_size,
            "disasm_size": disasm_size,
        }
    return None


def parse_shader_binary(blob):
    """Decode one struct radv_shader_binary_legacy, including its ISA."""
    if len(blob) < 0x60:
        raise ExtractError(5, "shader binary is %d bytes, too small" % len(blob))
    btype = struct.unpack_from("<I", blob, 0)[0]
    if btype != BIN_TYPE_LEGACY:
        raise ExtractError(5, "shader binary type is %d, expected legacy (0)" % btype)

    config = {}
    for name, off in CFG.items():
        config[name] = struct.unpack_from("<I", blob, off)[0]
    config["wgp_mode"] = blob[CFG_WGP_MODE]
    config["mem_ordered"] = blob[CFG_MEM_ORDERED]
    config["rsrc1"] = struct.unpack_from("<I", blob, CFG_RSRC1)[0]
    config["rsrc2"] = struct.unpack_from("<I", blob, CFG_RSRC2)[0]
    config["rsrc3"] = struct.unpack_from("<I", blob, CFG_RSRC3)[0]

    layout = _find_isa(blob)
    if layout is None:
        raise ExtractError(5, "cannot locate the code section (no consistent legacy header)")
    isa = blob[layout["code_start"]:layout["code_start"] + layout["exec_size"]]
    if len(isa) < 4 or struct.unpack_from("<I", isa, len(isa) - 4)[0] != S_END_PGM:
        raise ExtractError(5, "code section does not end in s_endpgm")

    config.update(layout)
    config["isa"] = isa
    config["isa_bytes"] = len(isa)
    # Stage 2C: keep the whole blob so decode_abi can read radv_userdata_locations.descriptor_sets.
    # It is not serialized (extract() strips it) -- only the derived ABI fields are.
    config["binary"] = blob
    return config


def decode_descriptor_sets(blob):
    """Decode radv_userdata_locations.descriptor_sets[0..7] from a shader binary.

    Each entry is `{ int8 sgpr_idx; uint8 num_sgprs; }` at 0x70 + 2*set. `sgpr_idx == -1` means the set is
    not in user data at all. `num_sgprs` is 1 for RADV's 32-bit descriptor-pointer mode (the shader rebuilds
    the high half itself) and 2 for a full 64-bit GPUVA. Returns a list of dicts, one per set.
    """
    sets = []
    for s in range(USERDATA_MAX_SETS):
        off = USERDATA_LOCATIONS_OFFSET + 2 * s
        if off + 2 > len(blob):
            break
        sgpr_idx = blob[off]
        if sgpr_idx >= 0x80:
            sgpr_idx -= 0x100
        num = blob[off + 1]
        sets.append({
            "set": s,
            "sgpr_idx": sgpr_idx,
            "num_sgprs": num,
            "in_user_data": sgpr_idx >= 0 and num > 0,
            "pointer_32bit": sgpr_idx >= 0 and num == 1,
        })
    return sets


def uses_32bit_descriptor_pointer(isa):
    """Does this ISA materialise the 0xFFFF8000 descriptor-set high half itself?

    In RADV's 32-bit descriptor-pointer mode ACO emits `s_movk_i32 sN, 0x8000` and then folds it into the
    set's user SGPR with `s_lshl`/`s_or`, forming (0xFFFF8000 << 32) | user_data. A 64-bit pointer mode has
    no such instruction. Detecting it in the ISA is what makes the placement requirement a property of the
    bytes rather than of a guess about the compiler.
    """
    if len(isa) < 4:
        return False
    for i in range(0, len(isa) - 3, 4):
        if struct.unpack_from("<I", isa, i)[0] == S_MOVK_I32_0x8000:
            return True
    return False


def decode_abi(config):
    """The ABI view the PM4 encoder consumes, derived from the compiler's own words."""
    r1, r2, r3 = config["rsrc1"], config["rsrc2"], config["rsrc3"]
    vgprs = config["num_vgprs"]
    vgprs_field = r1 & RSRC1_VGPRS_MASK
    lds_field = (r2 >> RSRC2_LDS_SIZE_SHIFT) & 0xFF
    desc_sets = decode_descriptor_sets(config.get("binary", b""))
    set0 = desc_sets[0] if desc_sets else {"sgpr_idx": -1, "num_sgprs": 0, "in_user_data": False,
                                          "pointer_32bit": False}
    ptr32 = uses_32bit_descriptor_pointer(config.get("isa", b""))
    return {
        "user_sgpr": (r2 >> RSRC2_USER_SGPR_SHIFT) & 0x1F,
        "tgid_x_en": bool(r2 & RSRC2_TGID_X_EN),
        "tgid_y_en": bool(r2 & RSRC2_TGID_Y_EN),
        "tgid_z_en": bool(r2 & RSRC2_TGID_Z_EN),
        "tg_size_en": bool(r2 & RSRC2_TG_SIZE_EN),
        "lds_size_field": lds_field,
        "lds_size_decoded": lds_field * 512,
        "vgprs_field": vgprs_field,
        "vgpr_encoding_matches_wave32": vgprs_field == (vgprs - 1) // 8,
        "vgpr_encoding_matches_wave64": vgprs_field == (vgprs - 1) // 4,
        "dx10_clamp": bool(r1 & RSRC1_DX10_CLAMP),
        "wgp_mode": bool(r1 & RSRC1_WGP_MODE),
        "inst_pref_size": (r3 >> RSRC3_INST_PREF_SHIFT) & 0x3F,
        "shared_vgpr_cnt": r3 & 0xF,
        # Stage 2C: where DescriptorSet 0's pointer lives, and in which width.
        "descriptor_sets": desc_sets,
        "set0_in_user_data": set0["in_user_data"],
        "set0_user_sgpr": set0["sgpr_idx"],
        "set0_num_sgprs": set0["num_sgprs"],
        "set0_pointer_32bit": bool(ptr32 and set0["pointer_32bit"]),
        "desc_ptr_high": DESC_PTR_32BIT_HIGH if (ptr32 and set0["pointer_32bit"]) else None,
    }



# ---- the whole extraction ------------------------------------------------------------------------

def extract(cache_bytes, driver_stats, subgroup_size=32):
    """Parse a cache blob and check it against the driver's own statistics."""
    parsed = parse_cache(cache_bytes)

    binaries = []
    for entry in parsed["entries"]:
        # A shader object's data is a legacy shader binary; the pipeline object in the same cache is a
        # short blob of shader hashes. Identify by structure -- type word plus an s_endpgm -- not by size.
        data = entry["data"]
        if len(data) < 0x60:
            continue
        if struct.unpack_from("<I", data, 0)[0] != BIN_TYPE_LEGACY:
            continue
        if data.find(struct.pack("<I", S_END_PGM)) < 0:
            continue
        binaries.append(parse_shader_binary(data))
    if not binaries:
        raise ExtractError(5, "the cache holds no legacy shader binary")

    config = max(binaries, key=lambda c: c["isa_bytes"])
    abi = decode_abi(config)

    problems = []
    driver_code = driver_stats.get("Code size")
    if driver_code is not None and driver_code != config["isa_bytes"]:
        problems.append("ISA is %d bytes, the driver reports %s" % (config["isa_bytes"], driver_code))
    for key, field in (("SGPRs", "num_sgprs"), ("VGPRs", "num_vgprs")):
        if key in driver_stats and driver_stats[key] != config[field]:
            problems.append("%s parsed %d, driver reports %s" % (field, config[field], driver_stats[key]))
    # The "LDS size" statistic is the LDS allocation, which RADV rounds up to its 1024-byte allocation
    # granularity on gfx10.3+ (ac_shader_get_lds_alloc_granularity). config.lds_size is the raw request,
    # so the two agree only after the same rounding.
    if "LDS size" in driver_stats:
        aligned = (config["lds_size"] + 1023) & ~1023
        if driver_stats["LDS size"] != aligned:
            problems.append("LDS parsed %d (aligned %d), driver reports %s"
                            % (config["lds_size"], aligned, driver_stats["LDS size"]))
    if subgroup_size != 32:
        problems.append("driver reports subgroupSize %d, not 32" % subgroup_size)
    if not abi["vgpr_encoding_matches_wave32"]:
        problems.append("RSRC1.VGPRS=%d is not the wave32 encoding of %d VGPRs"
                        % (abi["vgprs_field"], config["num_vgprs"]))
    if problems:
        raise ExtractError(6, "; ".join(problems))

    return {
        "device": {"vendor_id": parsed["vendor_id"], "device_id": parsed["device_id"],
                   "cache_uuid": parsed["uuid"].hex()},
        "subgroup_size": subgroup_size,
        "wave_size": 32,
        "driver_stats": driver_stats,
        "config": {k: v for k, v in config.items() if k not in ("isa", "binary")},
        "abi": abi,
        "isa_dwords": ["0x%08X" % struct.unpack_from("<I", config["isa"], i)[0]
                       for i in range(0, config["isa_bytes"], 4)],
    }


# ---- reporting -----------------------------------------------------------------------------------

def print_report(result, label="kernel"):
    config, abi = result["config"], result["abi"]
    print("%s: gfx1103 Wave32, extracted offline from the live RADV/ACO compiler" % label)
    print("  device            : vendor 0x%04X device 0x%04X, cache uuid %s"
          % (result["device"]["vendor_id"], result["device"]["device_id"],
             result["device"]["cache_uuid"]))
    print("  subgroupSize      : %d (the driver's own report)" % result["subgroup_size"])
    print("  ISA               : %d bytes (%d dwords), %s terminator"
          % (config["isa_bytes"], config["isa_bytes"] // 4, result["isa_dwords"][-1]))
    print("  COMPUTE_PGM_RSRC1 : 0x%08X  VGPRS field %d  DX10_CLAMP %d  WGP_MODE %d"
          % (config["rsrc1"], abi["vgprs_field"], abi["dx10_clamp"], abi["wgp_mode"]))
    print("  COMPUTE_PGM_RSRC2 : 0x%08X  USER_SGPR %d  TGID %d/%d/%d  LDS field %d (%d bytes)"
          % (config["rsrc2"], abi["user_sgpr"], abi["tgid_x_en"], abi["tgid_y_en"],
             abi["tgid_z_en"], abi["lds_size_field"], abi["lds_size_decoded"]))
    print("  COMPUTE_PGM_RSRC3 : 0x%08X  SHARED_VGPR_CNT %d  INST_PREF_SIZE %d"
          % (config["rsrc3"], abi["shared_vgpr_cnt"], abi["inst_pref_size"]))
    print("  registers         : %d SGPRs, %d VGPRs, LDS %d bytes, scratch %d bytes/wave"
          % (config["num_sgprs"], config["num_vgprs"], config["lds_size"],
             config["scratch_bytes_per_wave"]))
    if abi["set0_in_user_data"]:
        mode = "32-bit (high half fixed at 0x%08X)" % abi["desc_ptr_high"] if abi["set0_pointer_32bit"] \
               else "64-bit GPUVA"
        print("  DescriptorSet 0   : user SGPR %d, %d SGPR(s), %s"
              % (abi["set0_user_sgpr"], abi["set0_num_sgprs"], mode))
    else:
        print("  DescriptorSet 0   : not in user data (push-constant BDA shape)")
    print("  ISA dwords        :")
    dwords = result["isa_dwords"]
    for i in range(0, len(dwords), 4):
        print("    %s" % " ".join(dwords[i:i + 4]))


def emit_header(result, symbol, source_note=""):
    config, abi = result["config"], result["abi"]
    dwords = result["isa_dwords"]
    guard = symbol.upper()
    stats = result["driver_stats"]
    lines = [
        "/*",
        " * %s.h - generated by tools/radv_isa_extract.py. Do not edit by hand." % symbol,
        " *",
        " * " + (source_note or "Extracted from the project's own live RADV/ACO compiler."),
        " *",
        " * The machine code and the three COMPUTE_PGM_RSRC words below are the compiler's own output,",
        " * read back out of vkGetPipelineCacheData(); they were not hand-assembled. The driver's",
        " * VK_KHR_pipeline_executable_properties statistics agree with every field: Code size %s,"
        % stats.get("Code size"),
        " * SGPRs %s, VGPRs %s, LDS size %s, subgroupSize %s."
        % (stats.get("SGPRs"), stats.get("VGPRs"), stats.get("LDS size"), result["subgroup_size"]),
        " *",
        " * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0",
        " */",
        "#ifndef %s_H" % guard,
        "#define %s_H" % guard,
        "",
        "#include <stdint.h>",
        "",
        "#define %s_ISA_DWORDS %du" % (guard, len(dwords)),
        "#define %s_ISA_BYTES  %du" % (guard, config["isa_bytes"]),
        "#define %s_WAVE_SIZE  32u" % guard,
        "#define %s_VGPRS      %du" % (guard, config["num_vgprs"]),
        "#define %s_SGPRS      %du" % (guard, config["num_sgprs"]),
        "#define %s_LDS_BYTES  %du" % (guard, config["lds_size"]),
        "#define %s_USER_SGPR  %du" % (guard, abi["user_sgpr"]),
        "#define %s_RSRC1      0x%08Xu" % (guard, config["rsrc1"]),
        "#define %s_RSRC2      0x%08Xu" % (guard, config["rsrc2"]),
        "#define %s_RSRC3      0x%08Xu" % (guard, config["rsrc3"]),
        "",
    ]
    # Stage 2C: the descriptor-set ABI, when the kernel has one. These are the numbers the PM4 emitter needs
    # to put the descriptor-table pointer in the right COMPUTE_USER_DATA word at the right width.
    if abi["set0_in_user_data"]:
        lines += [
            "/* DescriptorSet 0, decoded from radv_userdata_locations.descriptor_sets[0]. */",
            "#define %s_SET0_USER_SGPR   %du" % (guard, abi["set0_user_sgpr"]),
            "#define %s_SET0_NUM_SGPRS   %du" % (guard, abi["set0_num_sgprs"]),
            "#define %s_SET0_PTR_32BIT   %du" % (guard, 1 if abi["set0_pointer_32bit"] else 0),
        ]
        if abi["set0_pointer_32bit"]:
            lines += ["#define %s_DESC_PTR_HIGH    0x%08Xu   /* the high half the ISA materialises */"
                      % (guard, abi["desc_ptr_high"])]
        lines += [""]
    lines += [
        "static const uint32_t %s_isa[%s_ISA_DWORDS] = {" % (symbol, guard),
    ]
    for i in range(0, len(dwords), 6):
        lines.append("    " + ", ".join(dwords[i:i + 6]) + ",")
    lines += ["};", "", "#endif /* %s_H */" % guard, ""]
    return "\n".join(lines)


# ---- selftest: the parser, against a cache this test builds itself -------------------------------

def _synthetic_cache(exec_words, rsrc1, rsrc2, rsrc3, num_sgprs, num_vgprs, lds_size):
    """Build a VkPipelineCache blob in the exact layout Mesa writes, for parser tests.

    `exec_words` is the executable region: real instructions ending in s_endpgm.
    ACO's trailing s_nop padding is added here, so code_size > exec_size exactly
    as in a real blob.
    """
    def shader_binary():
        assert exec_words[-1] == S_END_PGM, "the executable region must end in s_endpgm"
        code = b"".join(struct.pack("<I", d) for d in list(exec_words) + [S_NOP] * 4)
        exec_size = len(exec_words) * 4
        ir = b"a synthetic ACO IR string\0"
        disasm = b"a synthetic disassembly\0"
        head = bytearray(0x40)
        struct.pack_into("<I", head, 0x00, BIN_TYPE_LEGACY)
        struct.pack_into("<I", head, 0x04, num_sgprs)
        struct.pack_into("<I", head, 0x08, num_vgprs)
        struct.pack_into("<I", head, 0x18, lds_size)
        struct.pack_into("<I", head, 0x24, 0xC0)
        struct.pack_into("<I", head, 0x30, rsrc1)
        struct.pack_into("<I", head, 0x34, rsrc2)
        struct.pack_into("<I", head, 0x38, rsrc3)
        # The size run, immediately before data[]: code_size, exec_size, ir_size, disasm_size, 0, 0.
        sizes = bytearray(0x18)
        struct.pack_into("<IIII", sizes, 0x00, len(code), exec_size, len(ir), len(disasm))
        return bytes(head) + bytes(sizes) + code + ir + disasm

    binary = shader_binary()
    pipeline_obj = b"\x01\x00\x00\x00\x00\x00\x00\x00" * 3      # a small non-shader object
    header = bytearray(CACHE_HEADER_SIZE)
    struct.pack_into("<IIII", header, 0, CACHE_HEADER_SIZE, CACHE_HEADER_VERSION_ONE,
                     VK_PIPELINE_CACHE_HEADER_MAGIC, 0x1900)
    header[16:32] = bytes(range(16))
    blob = bytearray(header)
    blob += struct.pack("<I", 2)

    def add(key, data):
        nonlocal blob
        blob += struct.pack("<iII", -1, len(key), len(data)) + key
        while len(blob) % BLOB_ALIGN:
            blob += b"\0"
        blob += data

    add(b"k" * 32, pipeline_obj)
    add(b"h" * 32, binary)
    return bytes(blob)


def selftest():
    # The executable region: real instructions ending in s_endpgm. This is the shape a real blob has,
    # where exec_size stops at s_endpgm and code_size also covers ACO's trailing s_nop padding.
    exec_words = [0xD6460000, 0x04010C07, 0xBF870001, 0x7D980006, 0xBF850001, 0xDC520000,
                  0x027C0002, 0xBFB00000]
    cache = _synthetic_cache(exec_words, 0x202C0001, 0x0000008E, 0x00000030, 108, 16, 0)
    stats = {"Code size": len(exec_words) * 4, "SGPRs": 108, "VGPRs": 16, "LDS size": 0}
    result = extract(cache, stats, 32)

    checks = 0
    failures = 0

    def check(cond, what):
        nonlocal checks, failures
        checks += 1
        if not cond:
            failures += 1
            print("FAIL selftest: %s" % what)

    check(result["wave_size"] == 32, "wave size")
    check(result["config"]["isa_bytes"] == len(exec_words) * 4, "ISA length")
    check(result["isa_dwords"][-1] == "0xBFB00000", "s_endpgm terminator")
    check(result["abi"]["user_sgpr"] == 7, "USER_SGPR decode")
    check(result["abi"]["vgpr_encoding_matches_wave32"], "wave32 VGPR encoding")
    check(result["abi"]["lds_size_decoded"] == 0, "LDS decode")

    # The walk must consume the whole blob, and the shader object must be the one that carries the ISA.
    parsed = parse_cache(cache)
    check(parsed["walk_clean"], "cache walk consumed the blob")
    check(len(parsed["entries"]) == 2, "both cache objects found")

    # A cache whose ISA disagrees with the driver's "Code size" must be refused, not warned about.
    try:
        extract(cache, dict(stats, **{"Code size": 999}), 32)
    except ExtractError as exc:
        check(exc.code == 6, "code-size mismatch raises 6")
    else:
        check(False, "code-size mismatch was not refused")

    # So must a non-wave32 subgroup size.
    try:
        extract(cache, stats, 64)
    except ExtractError as exc:
        check(exc.code == 6, "subgroup 64 raises 6")
    else:
        check(False, "subgroup 64 was not refused")

    # A truncated cache is a parse failure, not a crash.
    try:
        parse_cache(cache[:40])
    except ExtractError as exc:
        check(exc.code == 5, "truncated cache raises 5")
    else:
        check(False, "truncated cache was not refused")

    if failures:
        print("radv_isa_extract --selftest: %d of %d checks FAILED" % (failures, checks))
        return 1
    print("radv_isa_extract --selftest: OK (%d checks)" % checks)
    return 0


def main(argv):
    ap = argparse.ArgumentParser(
        description="Parse a RADV pipeline cache into verified gfx1103 Wave32 ISA and hardware config.")
    ap.add_argument("--cache", help="VkPipelineCache blob written by tools/radv_isa_extract.c")
    ap.add_argument("--stats", help="JSON statistics written by tools/radv_isa_extract.c")
    ap.add_argument("--json", help="write the full result as JSON")
    ap.add_argument("--emit-header", help="write a C header carrying the ISA and config")
    ap.add_argument("--symbol", default="radv_kernel", help="C symbol prefix for --emit-header")
    ap.add_argument("--note", default="", help="source note for the generated header")
    ap.add_argument("--selftest", action="store_true", help="run the offline parser tests")
    args = ap.parse_args(argv)

    if args.selftest:
        return selftest()
    if not args.cache or not args.stats:
        ap.print_usage(sys.stderr)
        return 2

    with open(args.cache, "rb") as fh:
        cache_bytes = fh.read()
    with open(args.stats) as fh:
        driver = json.load(fh)
    stats = driver.get("statistics", driver)
    subgroup = int(driver.get("subgroupSize", 32))

    try:
        result = extract(cache_bytes, stats, subgroup)
    except ExtractError as exc:
        print("radv_isa_extract: %s" % exc, file=sys.stderr)
        return exc.code

    result["source"] = os.path.basename(args.cache)
    print_report(result, os.path.basename(args.cache))
    if args.json:
        with open(args.json, "w") as fh:
            json.dump(result, fh, indent=2, sort_keys=True)
            fh.write("\n")
        print("wrote %s" % args.json)
    if args.emit_header:
        with open(args.emit_header, "w") as fh:
            fh.write(emit_header(result, args.symbol, args.note))
        print("wrote %s" % args.emit_header)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
