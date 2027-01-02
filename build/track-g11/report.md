# Track G11 QuartzCore AIR diagnosis

## 1. Source and corpus

- Verified clean baseline commit `ea6692b4962f48d953246c24eccfdb7b029d8fc1` and tree `c726a9771a79b053f9c222422e8a63ec5940a8e2`.
- On macOS 26.7.2 (25G332), QuartzCore's installed `Resources/default.metallib` is a 160,153,248-byte universal container. Its MTLB AIR slice is at file offset 392 and contains exactly 1,618,272 bytes, 180 function-table entries and 180 AIR wrappers. The offset of each wrapper below was resolved through its function-table `OFFT` tag.
- The 557,392-byte, 31-wrapper library is confirmed by the live diagnostic. It was unavailable on disk under the installed QuartzCore framework, in its universal metallib, or in the QuartzCore image's file-backed shared-cache segments. Its source and entry names remain unverified.
- The four `fixed_vert` entries are candidates based on names and co-location in the AIR slice. The exact QuartzCore pairing for `Xc` is unverified.

Each gateway result below is `-4` (decode refusal), guard 0. Bit offsets are wrapper-relative, from the direct decoder with the same flags as the gateway's initial decode. The final column uses the current extended static initializer helper.

| Entry | Slice byte offset | Initial decoder status, block, record, bit | Static initializer decoder status, block, record, bit |
|---|---:|---|---|
| `fixed_frag_lpf_cpf` | 311868 | -22, 12, 1, 177024 | -21, 11, 20, 177260 |
| `fixed_frag_lph_cpf` | 198284 | -22, 12, 1, 187456 | -21, 11, 20, 187692 |
| `fixed_frag_lph_cph` | 84364 | -22, 12, 1, 192032 | -21, 11, 20, 192268 |
| `fixed_vert_lpf_gen` | 71436 | -20, 12, 44, 53916 | -20, 12, 44, 53916 |
| `fixed_vert_lpf_spc` | 60092 | -20, 12, 44, 50619 | -20, 12, 44, 50619 |
| `fixed_vert_lph_gen` | 47260 | -20, 12, 44, 53691 | -20, 12, 44, 53691 |
| `fixed_vert_lph_spc` | 35900 | -20, 12, 44, 50779 | -20, 12, 44, 50779 |

## 2. Phase 1 implementation and full-entry boundary

- The target entry is an uber-shader with 77 function definitions, 546 blocks, 30 switches, 41 entry parameters and 2,487 SSA-result instructions. Current bounded static-init admission stops at -21, block 11 record 20, bit 177260 after the ordinary gateway first refuses at -22, block 12 record 1, bit 177024. The 28-block CFG budget and single-block static-init emission do not represent this entry. G12 owns scalable CFG/switch decoding and function-constant dead-branch pruning. No support or compilation claim is made for the full QuartzCore function.
- The wrapper declares 60 function constants. Required declarations are `0:bool`, `4:bool`, `5:uchar`, `7-21:bool`, and `23-27:bool`. Optional declarations are `3:uchar`, `22:bool`, `28-29:uchar`, `31-32:uchar`, `34-37:uchar`, `38-43:bool`, `46:bool`, `47-58:uchar`, `59-60:uchar4`, `61-62:uchar2`, `63-64:bool`, and `65-66:uchar`. Indices 1, 2, 6, 30, 33, 44 and 45 are not declared. The observed Metal descriptor label is `Xc`.
- Static-init function-constant metadata now validates the AIR required flag as typed `i1`, recognizes the measured `bool`, `uchar`, `uchar2` and `uchar4` storage shapes, packs exact little-endian typed payloads, defaults omitted optional declarations to zero, and refuses absent required values or type/width mismatches. The ObjC function-constant encoder now passes each Metal data type's measured payload width. `newFunctionWithDescriptor:` carries indexed typed constants through retained AIR into strict compilation.
- The strict graphics validator adds a QuartzCore compositor marker with bounded fragment outputs, inputs, buffer/texture/sampler slots, render-target formats, user-SGPR ranges and NVSC argument slots. The 180-wrapper function remains rejected before this marker is emitted, so no QuartzCore NVSC or GFX11 ISA result is claimed. The marker path has not been reached by an installed compositor entry in this phase.
- The G11 regression checks synthetic typed `Xc` payload descriptors for Bool/UChar/UChar2/UChar4 and unsupported types, truncation refusal, the installed wrapper identity and exact decoder/gateway diagnostics. Existing Item 327 CoreDisplay coverage checks required-constant refusal and its successful two-constant specialization. These checks do not demonstrate a successful QuartzCore specialization.

## 3. Regression coverage

- Track G10 confirmed OpenGL 3/47 and CoreDisplay 4/4, with 145 checks, zero failures, zero forbidden images and zero process spawns. Item 327 exercises the CoreDisplay static-init path including missing required values and typed spec mismatch refusals.
- QuartzCore `fixed_frag_lpf_cpf` remains a strict G12 refusal. The 180-wrapper AIR slice also contains three fixed fragment siblings and four fixed vertex entries listed in the source table above. They have not been admitted or compiled. The 557,392-byte library remains unavailable as noted in section 1.

## 4. Verification

- `build_strict.sh` built `NVMTLDriver.strict` and the real-Mesa `libnullarc_air_nir.dylib` from the requested checkout. The zero-dependency self-test passed 38/38, the source audit returned `strict_path_zero_dependency_claim=true`, and the strict artifact audit passed for both artifacts. The bundle-wide audit correctly reports shared legacy anchors in the release bundle while excluding them from the strict path.
- `test_track_g11_quartzcore_fixed_frag.py` passed 35 decoder/gateway/typed-encoding checks and 11 real Objective-C descriptor checks in normal and ASan modes. `GPUPass` with specialized name `Xc` compiled using real Mesa, missing required index 1 failed closed with the expected message, and a type mismatch failed closed. The QuartzCore wrapper still reports -22 at block 12 record 1 for gateway admission and -21 at block 11 record 20, bit 177260 for static-init decode.
- Track G10 passed 145 checks with OpenGL 3/47 and CoreDisplay 4/4. G5 passed 324 cold/warm specializations and 700 refused masks. G7 passed 28 pipelines and 14 mixed submissions. G8 and G9 passed with real Mesa. Item 327 passed normal and ASan runs with real Mesa and its labelled test double.
- Item 283 passed 17 checks. Item 316 passed 677 checks plus real-Mesa frontend checks. Item 318 passed 1,409 checks with its real-Mesa CPU compiler path enabled. App-profile wiring passed 9 checks. Item 328 passed 6,878 checks. Privacy audit against the baseline reported zero violations.
- All validation was CPU-only and performed no GPU submissions, live installation edits or hardware acceptance testing.

## 5. Publication

The implementation was committed as `1db91291f0210e44194e028f7fcfe89a50220a9c` with author `AgnoyZ <73950618+AgnoyZ@users.noreply.github.com>` and no co-author trailer. Branch `AgnoyZ/p4-track-g11-quartzcore-compositor-shaders` is pushed to `origin`; non-draft PR #379 is open against `main`: https://github.com/AgnoyZ/nullarc/pull/379.
