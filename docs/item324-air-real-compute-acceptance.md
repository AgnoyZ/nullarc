# Item 324 — AIR 2J: real Apple AIR uint buffer `add_one` acceptance entry, provenance checks and negatives

- **Status:** CPU-only, offline investigation and fail-closed acceptance entry.
  The baseline PR #279 (`b22adb4`, branch `AgnoyZ/item323-air-native-compute`)
  already provides the hand-authored `item319_add_one` BUFFER_OPS fixture
  through strict gateway v3, Mesa NIR/ACO NVSC v2 and the 2I production
  Objective-C offline capture. This item adds the **explicit local real-artifact
  acceptance entry** for our own MSL target
  `item324_add_one` (`device uint *buf` in-place `buf[gid] = buf[gid] + 1u`),
  with source/compile-args/compiler-version/artifact/AIR-bitstream provenance,
  container-vs-bitcode classification and negative tests.
- **Measured availability on this host:** the Apple Metal compiler is **not
  installed**, and no project-owned genuine Apple AIR compute binary sample is
  present in the worktree or tracked history. The entry therefore reports
  **UNAVAILABLE** here and never pretends that a hand-authored bitcode fixture
  is genuine Apple AIR. No toolchain was installed; no decoder compatibility
  change was made without real evidence; no binary fixture was committed; no
  system state changed; no GPU submission was performed.
- **Independent PR base:** PR #279 at `b22adb4` (the PR was still open when this
  branch was created); the branch is `AgnoyZ/item324-apple-air-compute`.

## 1. Baseline and local real-input availability

| Check | Measured result |
| --- | --- |
| `commit` | `b22adb4e8733bdffd7f9f47b9b8e0c4f74ced1a2` (PR #279 head, mergeable/open) |
| `xcrun --sdk macosx --find metal` | `xcrun: error: unable to find utility "metal"` (exit 72) |
| `xcrun --sdk macosx --find metallib` | `xcrun: error: unable to find utility "metallib"` (exit 72) |
| `xcode-select -p` | `/Library/Developer/CommandLineTools` (no Xcode application, no Metal tool) |
| Tracked/workspace `.air` / `.metallib` | none found; `git rev-list --objects --all` has no `.air`/`.metallib` object |
| Existing `tests/fixtures/stage3_air/*.ll` | hand-written MIT AIR **text** fixtures, not compiled Apple bitcode |
| Existing Item 319/323 fixtures | original hand-authored version-2 bitcode writer; not Apple compiler output |

The existing `tools/item316_air_real_gen.py` probe follows the same rule and
exits 2 when `xcrun metal` is missing. No installation was attempted. The
project has no genuine local AIR compute sample, so the fallback required by the
item is implemented: a reusable explicit local real-artifact acceptance entry,
provenance checking, container distinction and negative examples.

## 2. Explicit acceptance entry: `tools/item324_air_real_accept.py`

The target MSL is embedded in the tool and is our own uint buffer `add_one`:

```metal
#include <metal_stdlib>
using namespace metal;

kernel void item324_add_one(device uint *buf [[buffer(0)]],
                           uint gid [[thread_position_in_grid]]) {
    buf[gid] = buf[gid] + 1u;
}
```

Commands (all CPU-only; no LLVM/legacy backend, no install, no GPU):

```sh
# Honest availability probe (exit 2 + UNAVAILABLE when Metal is absent)
nice -n 15 python3 -B tools/item324_air_real_accept.py probe --json

# Only on a host with the Apple Metal compiler: compile the MSL into ignored
# build output and write traceable provenance manifest(s). Also emits a
# metallib-container manifest when xcrun metallib is installed.
nice -n 15 python3 -B tools/item324_air_real_accept.py generate \
    --out-dir build/item324-air-real

# Explicit local genuine-artifact acceptance (requires local Metal recompile +
# Mesa NIR/ACO build tree, e.g. MESA_DIR=$HOME/gpu/stage3-phase0/mesa-min):
MESA_DIR=<external Mesa checkout> MESA_BUILD=<external Mesa build> \
  nice -n 15 python3 -B tools/item324_air_real_accept.py accept \
    --manifest build/item324-air-real/item324_add_one.air.manifest.json --json
```

### Provenance manifest (`nullarc-air-real-compute-manifest/1`)

`generate` records and `accept` strictly verifies:

- `kind: "apple-metal-compiler-air"`, `entry: "item324_add_one"`,
  `stage: "kernel"` and the expected operation/ABI/bindings/semantics:
  binding 0, `air.read_write`, `uint`, size/align 4/4, inputs
  `{10, 0xffffffff, 0, 0x80000000}` -> outputs `{11, 0, 1, 0x80000001}`;
- `source`: local MSL file name, byte length and SHA-256;
- `compiler`: `tool: "xcrun --sdk macosx metal"`, SDK `macosx` and the exact
  `metal --version` output;
- `compile`: the canonical argv
  `xcrun --sdk macosx metal -c <source> -o <air>` and the compiled `.air`
  SHA-256 (no arbitrary manifest-supplied command is ever executed);
- `artifact`: file name, full container fingerprint (bytes + SHA-256),
  classified **container kind**, and separate blob/air offsets and SHA-256 values.

### Container vs AIR bitcode (explicitly distinguished)

The tool classifies the artifact bytes without any LLVM parser:

| Kind | Magic/bytes | Blob (decoder input) | AIR bitstream |
| --- | --- | --- | --- |
| `air-bitcode-raw` | `BC C0 DE` | same bytes | same bytes |
| `air-bitcode-wrapper` | `DE C0 17 0B` version-0 Darwin wrapper | wrapper blob offset 0, length `offset+size` | raw bitstream at wrapper `offset`, length `size` |
| `metallib` | `MTLB` container | each embedded wrapper blob at its container offset | raw bitstream inside that wrapper |

Each level has its own offset, length and SHA-256 (`container_sha256` for the
whole artifact, `blob_sha256` for the AIR bitcode unit, `air_sha256` for the raw
bitstream). A wrapper/container hash is never confused with the AIR bitstream
hash; a metallib without exactly one blob requires an explicit `blob_index`;
malformed wrappers, trailing data, bad magic and truncated containers fail closed.

### Anti-fake provenance and rejection boundaries

`accept` never passes on manifest hashes alone. After static manifest/artifact
checks it requires the **local Apple Metal compiler** to recompile the recorded
MSL source with the canonical recorded arguments into a temporary directory and
match the supplied artifact's AIR bitstream/blob fingerprints byte-for-byte.
Consequences:

- hand-authored bitcode (including the Item 319/323 fixture) + a self-consistent
  fabricated manifest is rejected: no Metal compiler -> `UNAVAILABLE` (exit 2),
  or Metal present -> recompiled-hash mismatch `REJECTED` (exit 3);
- a manifest-declared artifact with no local source/compiler verification is
  never accepted, and no fallback to hand-authored samples exists;
- container/bitcode mix-ups (raw vs wrapper vs MTLB), wrong `--artifact`,
  missing source, hash/byte/length mismatches, traversal filenames, non-canonical
  compile argv, wrong expected semantics/ABI and malformed containers are
  rejected with explicit reasons.

### Full acceptance stages (only after provenance passes)

1. **Strict C decode + Mesa NIR/ACO:** `tests/item324_air_real_accept.c` runs
   the production `nvmtl_air_strict_compile_expected()` (gateway v3 BUFFER_OPS
   decoder -> NVSC v2 strict compile) against the real `libnullarc_air_nir.dylib`
   built by the existing `tools/stage3_air_nir_poc/build_dylib.sh` from
   `MESA_DIR`/`MESA_BUILD`. It checks the canonical text/entry, compute summary,
   decoded semantic model with an independent evaluator for the expected results
   above, direct ABI (2 USER_DATA words, binding 0, read_write, size/align 4/4,
   64x1x1, no scalars), ISA `s_endpgm`, NVSC pipeline info, and an offline
   capture through the real native dispatch preparation + PM4 packet-walk gate.
   It links with forbidden-call instrumentation (no LLVM/air-opt/legacy
   translator/Vulkan; only the native frontend dylib may be dlopen'ed).
2. **2I production Objective-C offline capture:** `tests/item324_air_objc_accept.m`
   executes the real `NVMTLDevice.m` strict path (`NVMTL_AIR_STRICT=1`):
   `newLibraryWithData:error:`, `newFunctionWithName:`, compute PSO, host
   buffer, encoder binding/dispatch, `endEncoding` and `commit`. It asserts the
   production strict capture record (binding 0, read_write, required 256 bytes,
   USER_DATA pointer, PM4 packet walk), unchanged host contents, refusal error
   containing `strict AIR offline capture validated` and
   `GPU submission disabled in strict mode`, both callbacks and no forbidden
   runtime fallback. A raw AIR artifact is wrapped deterministically only at the
   library-loading container boundary; wrapper/MTLB artifacts are passed as-is.
3. **Evidence cross-check:** strict C and Objective-C evidence lines must match
   (`isa_bytes`, `fnv1a`, `pm4_dwords`, `user_sgprs`, `binding`, `access`, `flags`,
   `tg`, `required`). A positive run prints `ACCEPTED` only after all three stages.

## 3. Negative examples and non-duplication

`tests/test_item324_air_real_acceptance.py` is hermetic and does not repeat the
Item 323 gateway/pipeline/capture or objective-C integration assertions. It
focuses on the new entry/provenance surface:

- honest probe/generate unavailability check (`UNAVAILABLE`, exit 2, no files);
- raw vs Darwin-wrapper vs MTLB classification with distinct container/blob/AIR
  hashes, ambiguous multi-blob container refusal, malformed wrapper/container
  negatives;
- static manifest mutations (schema/kind/entry/stage/expected/compiler/argv/
  hashes/bytes/paths/container/blob/AIR fields) all rejected;
- wrapper-declared-as-raw container confusion rejected; metallib embedded AIR
  hash mismatch rejected; self-consistent metallib manifest statically accepted;
- the existing Item 323 hand-authored fixture with a self-consistent fake
  Apple-compiler manifest: static check separates hash consistency from compiler
  authenticity, and the full `accept` CLI never passes it (`UNAVAILABLE` here,
  `REJECTED` with a compiler), emits no acceptance evidence;
- builds the real strict C acceptance harness under ASan/UBSan, audits its
  dependencies, and verifies a malformed AIR artifact fails closed with
  `REFUSED` and no evidence (no fake positive);
- syntax-checks the Objective-C acceptance harness when Vulkan headers exist.

## 4. Verification (CPU-only; offline)

```sh
nice -n 15 python3 -B tests/test_item324_air_real_acceptance.py
nice -n 15 make -j1 test-item324-air-real-acceptance
```

The runner is registered as the single-task offline CI suite
`item324-air-real-acceptance` (`--jobs 1`) and in `check-wave18c`. This item
does not install anything, does not write real binaries into the repository and
does not submit GPU work.

Measured on this host (CPU-only, offline):
- `nice -n 15 python3 -B tests/test_item324_air_real_acceptance.py`: **PASS**
  200 checks; probe reports `metal=False metallib=False local_real_artifacts=0
  status=unavailable`; strict C acceptance harness builds under ASan/UBSan and
  refuses malformed AIR; ObjC acceptance harness syntax check passes.
- Separate CPU-only link check of `tests/item324_air_objc_accept.m` against the
  production objects: binary builds and passes the dependency audit (system
  frameworks only, no LLVM/air-opt/translator/Vulkan); a malformed artifact is
  refused (`strict library load refused: newLibraryWithData: translation
  produced nothing`), with no GPU submission.
- Full offline CI `nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1`:
  **OVERALL PASS**, 103/103 suites PASS, 0 FAIL/TIMEOUT/SKIPPED (duration
  960.786 s, generated `2026-12-26T22:05:26Z`), including
  `item324-air-real-acceptance` PASS (10.068 s), `item323-air-compute-capture`
  PASS (11.034 s) and `item323-air-objc-integration` PASS (31.439 s).
- Privacy audit `.github/scripts/privacy_audit.py --diff origin/main`:
  OK (29 files scanned, 0 violations); self-test PASS.
- Dependency audit `tools/audit_native_g2_dependencies.py --format json`:
  `ok=true`, 0 violations, 32 standalone-core files; `--self-test`
  `audit_native_g2_dependencies: self-test OK`.

## 5. Explicit unavailable state and remaining work

- **Unavailable now:** genuine Apple AIR generation/acceptance could not run
  because `xcrun metal` (and `metallib`) is absent and no project-owned genuine
  AIR artifact exists. Therefore no claim is made that real Apple AIR passes the
  strict gateway/decoder/Mesa/ObjC path, and no speculative decoder relaxation
  was added.
- **First step on a host with the Apple Metal toolchain:**
  `python3 -B tools/item324_air_real_accept.py generate`; then `accept` with the
  Mesa build tree. If the real Apple AIR bitcode differs from the proven hand
  authored subset (for example newer record codes, metadata, attributes or
  pointer/argument spellings), the acceptance harness will fail closed with the
  exact structured rejection; only a minimal compatibility fix backed by that
  real artifact evidence should follow, preserving rejection of every other
  shape.
- **No GPU execution:** strict Objective-C commit still always refuses
  submission; the acceptance entry is an offline pre-submission validation of
  semantics, ABI, bindings, ISA and PM4 capture, not a hardware acceptance.
