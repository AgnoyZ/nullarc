# VCN 4.0.2 — AV1/VP9 decode, zero-copy output and encoder enhancements

Status: **Stage 1 offline implementation + unit tests** (no live kext, EFI, NVRAM or
`/Library/GPUBundles` changes). Hardware acceptance is a separate Stage 2 step.

## Decode path

### Zero-redundant-copy VT output
The VideoToolbox decode backend decodes directly into the caller's locked
`CVPixelBuffer` planes (or a caller-supplied sink). The intermediate linear frame
allocation/copy is gone; parity tests assert identical bytes between the direct
sink path and the former copy path and assert zero intermediate-plane bytes.

### VP9 (`vp09`) and AV1 (`av01`)
- Parsers: `src/vcn/phx_vp9_parser.*`, `src/vcn/phx_av1_parser.*` (VP9 Profiles
  0/2 8/10-bit, segmentation, loop filter deltas, tiling; AV1 sequence/frame OBU,
  8/10-bit, CDEF/restoration/segmentation/film grain, show-existing/hidden).
- VCN 4.0.2 message builders: `src/vcn/phx_vp9_vcn.*`, `src/vcn/phx_av1_vcn.*`
  use the Mesa `rvcn_dec_message_vp9_t` / `rvcn_dec_message_av1_t` layouts and
  embedded tables (`Vp9ProbsSegment` 2560 B, `Av1SegmentFg` 20736 B; embedded
  payload 3584 B / 25344 B; prob-table command `kFlagProbTable`).
- DPB/reorder/PTS: `Vp9Decoder`, `Av1Decoder` with 8-slot reference maps and
  show_existing support; formats NV12 (8-bit) and P010 (10-bit).
- Routing/VT: `phxvcnvt.m` registers `vp09` and `av01`; `vpcC` / `av1C` config
  parsing in `phxvcnvt_decoder.mm`; `vt::Session` / `Registry` plan alignment 64.
  Existing H.264 / HEVC UserClient ABI and `kKextBuild` are unchanged.
- Gates: `NVMTL_VCNVT=1` / `NVMTL_VCN_VT=1` as before; opt-out kill switches
  `PHXVCNVT_NO_VP9=1`, `PHXVCNVT_NO_AV1=1`, `PHXVCNVT_NO_ENCODER=1`.

### Coherent arena budget (legacy live pool 58 MiB = 60,817,408 B; max 128 MiB)
`coherentDpbSlotsForStream` raises kernel DPB slots (1..32) until the client
high-water fits. Fixed VP9 (~10.36 MiB) and AV1 (~34.70 MiB) hardware contexts
dominate small geometries, and AV1 exceeds the 58 MiB pool at 1080p. Callers
fail closed (`kVTVideoDecoderUnsupportedDataFormatErr` / planner 0) and
VideoToolbox falls back to software; no partial allocation.

| Stream (refs) | Client bytes | Slots @58 MiB | Slots @128 MiB |
|---|---:|---:|---:|
| 1080p 8-bit H.264 (4) | 26,591,232 | 8 | 8 |
| 1080p 8-bit HEVC (4) | 21,094,720 | 6 | 6 |
| 1080p 8-bit VP9 (8) | 44,550,912 | 14 | 14 |
| 1080p 8-bit AV1 (8) | 70,104,832 | 0 | 22 |
| 1080p 10-bit H.264 (4) | 44,138,496 | 6 | 6 |
| 1080p 10-bit HEVC (4) | 38,461,440 | 6 | 6 |
| 1080p 10-bit VP9 (8) | 73,861,888 | 0 | 11 |
| 1080p 10-bit AV1 (8) | 99,350,272 | 0 | 15 |
| 4K 8-bit H.264 (4) | 100,540,416 | 0 | 8 |
| 4K 8-bit HEVC (4) | 77,974,144 | 0 | 6 |
| 4K 8-bit VP9 (8) | 136,465,152 | 0 | 0 (refs 2: 4) |
| 4K 8-bit AV1 (8) | 162,019,072 | 0 | 0 (refs 2: 6) |
| 4K 10-bit H.264 (4) | 175,742,976 | 0 | 0 |
| 4K 10-bit HEVC (4) | 152,864,768 | 0 | 0 |
| 4K 10-bit VP9 (8) | 261,868,288 | 0 | 0 (refs 2: 4) |
| 4K 10-bit AV1 (8) | 287,356,672 | 0 | 0 |

VP9/AV1 always use 64-row DPB alignment; HEVC 10-bit also uses 64. The
`coherentDpbSlotsForStream` planner returns 0 whenever no slot count in 1..32
can fit the pool; tests cover the legacy 58 MiB and 128 MiB boundaries.

## HEVC Main10 10-bit encode (`EncodePixelFormat::P010`)

- `EncodeConfig::bitDepth` (8/10); 10-bit is accepted only with HEVC. Invalid
  H.264 10-bit or other bit depths fail closed.
- `EncodeMemoryPlan` matches Mesa `radv_video_enc.c::dpb_image_sizes`: DPB luma
  and chroma sizes are doubled for 10-bit; `inputRowBytes` is `inputPitch * 2`
  for P010 (element pitch remains aligned width, matching Mesa `surf_pitch`).
- `copyInputFrame` copies P010 16-bit little-endian planes with right/bottom edge
  replication (luma sample replication, 4-byte U/V pair replication).
- IB: `ctx.swizzle_mode = kRecSwizzle10BitVcn4` (`0x10000000`, Mesa
  `RENCODE_REC_SWIZZLE_MODE_8x8_1D_THIN_12_24BPP_VCN4`), input format
  `kColorBitDepth10` + `kColorPackingP010`, output format `kColorBitDepth10`.
- Parameter sets: `buildHevcVps/Sps` write `general_profile_idc=2` (Main 10),
  compatibility bits for Main/Main10, and `bit_depth_luma/chroma_minus8=2`.
- VT plug-in: advertises `kVTProfileLevel_HEVC_Main10_AutoLevel`, accepts
  `kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange` ('x420') for HEVC,
  tracks explicit ProfileLevel vs auto-detected input depth, opens the
  UserClient with `bitDepth=10` and P010 frame sizing (`w*h*3`), and builds the
  format description from the Main10 parameter sets.

## B-frame audit (VCN 4.0.2 / Mesa radv) — disabled by default

The current encoder remains **IPPP-only** (`max_dec_pic_buffering_minus1=1`,
`max_num_reorder_pics=0`, DPB slots 2, `AllowFrameReordering` reports false,
DTS == PTS, synchronous 1-in-1-out emission). B-frames are not enabled because
the following Mesa-verified deltas and VT semantics are missing and cannot be
validated offline:

1. **H.264 B slices**
   - Mesa `radv_enc_spec_misc_h264` sets `b_picture_enabled=1` for VCN >= 3
     (`enc_pic.hevc_spec_misc` analogue does not exist for HEVC).
   - `radv_enc_slice_header` B path needs `slice_type=6`, `direct_spatial_mv_pred_flag`,
     L0 **and** L1 `ref_pic_list_modification` flags, optional
     `num_ref_idx_active_override_flag` with both L0/L1 counts, `nal_ref_idc=0x01`
     (non-reference B) and no `dec_ref_pic_marking` syntax for non-reference NALs.
   - `rvcn_enc_h264_encode_params_t` (VCN4) already carries
     `l0_reference_picture1_index` and `l1_reference_picture0_index` plus both
     reference picture infos; the current `emitH264EncParamsV4` sets L1 to 0 and
     `is_reference=1`, so it must be parameterized for L0/L1 slots and
     non-reference B.
   - DPB must hold at least 3 reconstructed pictures (L0 ref, L1 ref, current),
     with `num_reconstructed_pictures` covering all active slots and the H.264
     colloc buffer at offset 0 (already reserved by `plan.collocBytes`).
   - VPS-like bitstream headers: SPS needs `max_num_ref_frames >= 2`,
     `max_num_reorder_frames > 0`, `max_dec_frame_buffering >= 3`; PPS default
     active ref counts and slice headers must agree.
2. **HEVC B slices**
   - Mesa selects `RENCODE_V2_IB_PARAM_HEVC_ENCODE_PARAMS`
     (`kCmdEncParamsHevc`, `0x00100005`) **only for VCN >= 5**
     (`ac_vcn_enc.c`: `enc_hw_ver >= RADV_VIDEO_ENC_HW_5`); VCN 4.0.2 emits no
     HEVC ref-list message. B support would rely on the slice-header template
     inline ST-RPS (`num_negative_pics`/`num_positive_pics`, `delta_poc_s0/s1`)
     plus firmware matching those POCs to DPB slots from previously encoded
     frames — this behaviour is not verified on the 780M.
   - VCN4 HEVC slice template additions: `slice_type=0` (B),
     `mvd_l1_zero_flag`, `collocated_from_l0_flag` (when temporal MVP),
     positive/negative RPS entries, and `reference_picture_index = L0[0]`.
   - SPS/VPS `max_dec_pic_buffering_minus1 >= 2`, `max_num_reorder_pics >= 1`,
     DPB slots >= 3.
3. **VideoToolbox emission**
   - B-frame encoding requires a lookahead/reorder queue (encode display order,
     emit decode order with correct PTS/DTS and `AllowFrameReordering=true`),
     pending-frame accounting, and correct `NotSync`/`DependsOnOthers` flags for
     B/P/I samples. The current plug-in emits synchronously with DTS == PTS and
     reports `NumberOfPendingFrames = 0`.

### Proposed opt-in design (future)
Gate on `kVTCompressionPropertyKey_AllowFrameReordering == true` **and**
`PHXVCNVT_ENC_BFRAMES=1`, default off, only when `lowLatency == false`.
Add `EncodeConfig::bFrames` (0 default; 1–2 validated), DPB slots =
`bFrames + 2`, parameter sets with reorder fields, H.264 L0/L1 ref info and
non-reference marking, HEVC RPS B slice headers, a bounded input lookahead queue,
and decode-order output timing. Offline tests must parse emitted B slices and
DPI/DTS ordering; Stage 2 must validate decode of the output with Apple's
software VideoToolbox decoder and PTS/DTS reorder behavior before enabling.

## Offline test entry points
- `make test-vcn` — parsers, VCN messages, session layouts, coherent arena
  budgets, transport validation, VP9/AV1 decoders, encoder session (H.264, HEVC
  Main, HEVC Main10 P010).
- `make test-vt` (with `NVMTL_VCN_VT` / `NVMTL_VCNVT` unset for fail-closed) —
  routing, backend, registration, mock VT sessions, real-pipeline fake-kernel
  VP9/AV1 1080p, VT encode session H.264/HEVC/Main10.
