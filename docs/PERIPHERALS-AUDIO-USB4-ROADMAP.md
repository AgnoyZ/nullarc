# NullArc Peripherals Audit & Engineering Roadmap: AMD ACP/PDM Mic, Analog HDA, DCN 3.1.4 HDMI/DP Audio & USB4/Type-C Topology (Item 139)

Status: **Read-Only Hardware & Codebase Audit Complete (Zero Live Mutations)**.

> **Safety & Privacy Notice:** This document is generated from a strictly read-only audit of the Phoenix / Hawk Point (`gfx1103`) platform and the NullArc repository (`main`). Only public PCI vendor/device/subsystem IDs, HDA codec IDs, ACPI device names, and architectural register offsets appear below. No serial numbers, SMBIOS UUIDs, MAC addresses, raw ACPI/IOReg dumps, usernames, or private host paths are included.

---

## 1. Executive Summary & Feasibility Matrix

On AMD Phoenix / Hawk Point laptops (such as the ThinkBook 16 G6+ AHP reference host, Radeon 780M `1002:1900`), peripheral audio and Type-C/USB4 functions are split across three internal PCIe GPP bridges (`GP17` at `0:8:1`, `GP19` at `0:8:3`, and `GP12` at `0:4:1`). While core GPU acceleration (`PhxBringup` + `PhxAccel`), VCN 4.0.2 video, analog speakers, and basic USB 3.x / Type-C data are operational, four distinct peripheral gaps remain:

| Domain | Hardware PCI / Codec ID | Current Live State | Feasibility Tier | Engineering Path |
|---|---|---|---|---|
| **1. AMD ACP 6.3 PDM Internal Array Mic** | `1022:15e2` rev `0x63` (subsys `17aa:389b`, `GP17/ACP@5`) | **Unbound** (no macOS kext); laptop DMIC array silent | **Tier 3 — High Effort / Research** | Cannot be driven by `AppleALC`. Immediate workaround: USB/BT mic or 3.5mm TRRS headset mic. Long-term option: standalone `IOAudioEngine` ACP 6.3 PDM DMA kext (ported from Linux `sound/soc/amd/ps/`). |
| **2. Analog HDA Speakers & 3.5mm Jack** | `1022:15e3` (`GP17/AZAL@6` -> `HDEF`), Realtek `ALC257` (`0x10ec:0x0257` rev `0x00100001`) | **Active** via `AppleALC 1.9.9` + `SimpleHDA 1.0.1` (`LayoutID=7`) | **Tier 1 — Immediate Polish** | Reconcile `layout-id=7` vs `alc-layout-id=11` mismatch; verify 3.5mm TRRS combo-jack mic routing (`NID 0x19`), jack-sense EAPD (`NID 0x14`/`0x21`), and wake verb reinit (`alc-sleep-status`). |
| **3. DCN 3.1.4 HDMI / USB-C DP Audio (Azalia / AFMT)** | `1002:1640` (subsys `17aa:3836`, `GP17/HDAU@1`) | **Unbound** (`AppleHDAController` not attached, `hda-gfx` missing; `PhxAMDFB` single built-in pipe only) | **Tier 2 — Co-Requisite with External Display** | Implement DCN 3.1.4 AFMT/Azalia ELD, N/CTS DTO, and audio packet registers in `PhxAccel` alongside multi-pipe HDMI/DP modesetting; bind `HDAU` via matching `hda-gfx` + `connector-type`/`av-signal-type`. |
| **4. USB4 / Type-C Port Topology & Wake Stability** | `XHC0/1` (`1022:15b9`/`15ba`), `XHC3/4` (`1022:15c0`/`15c1`), `NHI1` (`1022:1669`), `GP12` (`1022:14ef`) | **USB 3.x Active** (13 mapped ports via `USBToolBox 1.2.0`), **NHI1 Unbound** | **Tier 1 (USB3/Wake) / Tier 4 (Native USB4 CM)** | Keep `XHC3`/`XHC4` mapped as `UsbConnector=9` with clean `_UPC`/`_PLD` + `USBX` limits; fix `XHC1` HS01/SS01 companion asymmetry. Native OS-managed USB4 PCIe tunneling on AMD `1022:1669` has no macOS Connection Manager driver and is out of near-term scope. |

### Sanitized Reproducible Audit Tool

Every live finding in this document can be re-verified read-only on any NullArc host (or in CI offline mode) via [`tools/audit_peripherals_audio_usb4.py`](../tools/audit_peripherals_audio_usb4.py):

```bash
# Offline regression & PII scrubber verification
nice -n 15 python3 -m unittest tests/test_audit_peripherals_audio_usb4.py

# Read-only live host audit (auto-scrubs UUIDs, MACs, serials, private user paths)
python3 tools/audit_peripherals_audio_usb4.py --json
python3 tools/audit_peripherals_audio_usb4.py --markdown
```

---

## 2. Live Host & Codebase Audit Evidence (Sanitized)

### 2.1 PCI Function Map (`GP12`, `GP17`, `GP19`)

Read-only `ioreg` inspection of the Hawk Point (`1002:1900`, macOS 26.7.2 / Darwin 25.6.0) baseline confirms the exact PCI topology:

| Bridge / Function | PCI BDF | Vendor:Device | Subsystem | Class | Rev | ACPI Path | Attached macOS Driver |
|---|---|---|---|---|---|---|---|
| `GP12` | `0:4:1` | `1022:14ef` | — | `0x060400` | `0x00` | `/_SB/PCI0@0/GP12@40001` | `IOPCI2PCIBridge` (USB4 PCIe tunnel root port, empty) |
| `GP17/VGA` | `100:0:0` | `1002:1900` | `17aa:3801` | `0x030000` | `0xcc` | `/_SB/PCI0@0/GP17@80001/VGA@0` | `PhxBringup`, `PhxAMDFB`, `NMXAccel` (`hda-gfx=onboard-1`) |
| `GP17/HDAU` | `100:0:1` | `1002:1640` | `17aa:3836` | `0x040300` | `0x00` | `/_SB/PCI0@0/GP17@80001/HDAU@1` | **None** (`layout-id=7`, `hda-gfx` absent) |
| `GP17/XHC0` | `100:0:3` | `1022:15b9` | `17aa:380b` | `0x0c0330` | `0x00` | `/_SB/PCI0@0/GP17@80001/XHC0@3` | `AppleUSBXHCIPCI` (7 mapped ports, USBToolBox) |
| `GP17/XHC1` | `100:0:4` | `1022:15ba` | `17aa:380a` | `0x0c0330` | `0x00` | `/_SB/PCI0@0/GP17@80001/XHC1@4` | `AppleUSBXHCIPCI` (2 mapped ports, USBToolBox) |
| `GP17/ACP` | `100:0:5` | `1022:15e2` | `17aa:389b` | `0x048000` | `0x63` | `/_SB/PCI0@0/GP17@80001/ACP@5` | **None** (ACP 6.3 Pink Sardine / Hawk Point) |
| `GP17/HDEF` | `100:0:6` | `1022:15e3` | `17aa:3896` | `0x040300` | `0x00` | `/_SB/PCI0@0/GP17@80001/AZAL@6` | `AppleHDAController` -> `IOHDACodecDevice` (`ALC257`) |
| `GP19/XHC2` | `102:0:0` | `1022:14ec` | `17aa:3845` | `0x130000` | `0x00` | `/_SB/PCI0@0/GP19@80003/XHC2@0` | None (AMD PCIe dummy function) |
| `GP19/XHC3` | `102:0:3` | `1022:15c0` | `17aa:3805` | `0x0c0330` | `0x00` | `/_SB/PCI0@0/GP19@80003/XHC3@3` | `AppleUSBXHCIPCI` (2 mapped Type-C ports) |
| `GP19/XHC4` | `102:0:4` | `1022:15c1` | `17aa:3804` | `0x0c0330` | `0x00` | `/_SB/PCI0@0/GP19@80003/XHC4@4` | `AppleUSBXHCIPCI` (2 mapped Type-C ports) |
| `GP19/NHI1` | `102:0:6` | `1022:1669` | `1022:1669` | `0x0c0340` | `0x00` | `/_SB/PCI0@0/GP19@80003/NHI1@6` | **None** (AMD Pink Sardine USB4 Host Router) |

Loaded peripheral-relevant kexts on the reference host: `Lilu (1.7.3)`, `AppleALC (1.9.9)`, `SimpleHDA (1.0.1)`, `USBToolBox (1.2.0)`, `AppleUSBXHCI / AppleUSBXHCIPCI (1.2)`, `IOAudioFamily (740.1)`, `AudioAUUC (1.70)`, `PhxBringup (1.0.0)`, `PhxAccel (0.3)`. Notice `WhateverGreen` and `AppleThunderboltNHI` are **not** loaded.

### 2.2 NullArc Codebase Audio / DCN Endpoint Audit

Inspection of `src/phxaccel/`, `src/phxbringup/`, and `src/amd/` confirms:

1. **Zero HDA / Azalia / ACP code exists in `src/phxbringup/` or `src/phxaccel/`.**
   - `PhxBringup` and `PhxAccel` exclusively match the iGPU display/compute function (`1002:1900`, `1002:15bf`, `1002:15c8`, `1002:164e`) and never bind `1002:1640` (`HDAU`) or `1022:15e2` (`ACP`).
2. **`PhxAMDFB` exposes a single built-in framebuffer with no audio connector metadata.**
   - In [`src/phxaccel/accel/phxfb.cpp`](../src/phxaccel/accel/phxfb.cpp) lines 4514–4522 and 4828–4829, `PhxAMDFB::getAttributeForConnection()` returns `kIOConnectionBuiltIn` for `kConnectionFlags`, publishes `IOFBDependentIndex = 0`, and sets neither `connector-type`, `av-signal-type`, `hda-gfx`, nor `kConnectionAudio` / audio stream routing hooks.
3. **DCN 3.1.4 HDMI helper explicitly disables audio today.**
   - [`src/amd/phx_dcn314_hdmi.h`](../src/amd/phx_dcn314_hdmi.h) (lines 20–21, 100–103, 137) documents: *"No audio endpoint: the macOS side has no HDMI audio, which is Linux's configuration without one (`stream_res.audio == NULL`, as with `amdgpu.audio=0`): no `az_configure` / `setup_audio_output`, `enable_audio` false."*
   - [`src/amd/phx_dcn314_prog_regs.h`](../src/amd/phx_dcn314_prog_regs.h) (lines 274–279) already defines five AFMT/HDMI audio-adjacent register fields on `DIG0`/`AFMT0` (`kHdmiAudioInfoSend` `0x05559`, `kHdmiAudioInfoLine` `0x0555a`, `kAfmtAudioClockEn` `0x05570`, `kAfmtAudioInfoUpdate` `0x05543`), which are currently used only to keep AVI/InfoFrame clocking alive for DVI/HDMI video without enabling audio packetization or Azalia endpoint handoff.

---

## 3. Deep-Dive Domain Analysis

### 3.1 Domain 1: AMD ACP 6.3 / PDM Internal Array Microphone (`1022:15e2` rev `0x63`)

#### Hardware Architecture vs. HDA Codec Path
On modern AMD Ryzen 7040/8040 (Phoenix / Hawk Point) laptops, the lid-mounted dual-element digital MEMS microphone array is **physically wired directly to the AMD Audio CoProcessor (ACP 6.3) PDM controller**, *not* to the Realtek ALC257 HDA codec (`1022:15e3`):

```
[Dual Digital MEMS Mics] --(PDM_CLK / PDM_DATA)--> [ACP 6.3 PCI 1022:15e2 rev 0x63]
                                                       |-- MMIO BAR0 (ACP_PGFSM, ACP_CLKMUX, ACP_WOV_*)
                                                       |-- PDM Decimation Filter (PDM -> 16/24-bit PCM)
                                                       |-- System-RAM Ring Buffer DMA (4 KiB PTE table)
                                                       |-- PCI MSI/INTx Period Interrupt (WOV_DMA_INTR)
                                                       `-- ACPI children: HDA0(_ADR=1), I2SC(3), SDWC(5), SDWS(6), USBS(7)

[Speakers + 3.5mm TRRS Jack] <--(Analog)--> [Realtek ALC257 0x10ec:0x0257] <--(HDA Link)--> [AZAL/HDEF 1022:15e3]
```

Key architectural consequences confirmed against Linux `sound/soc/amd/ps/` (`pci-ps.c`, `acp63.h`, `ps-pdm-dma.c`) and `sound/soc/amd/yc/`:
- **Why `AppleALC` can never drive the internal DMIC:** `AppleALC` patches Apple's `AppleHDA` / `AppleHDAController` over an Intel HDA link (CORB/RIRB verbs + HDA BDL streams). `1022:15e2` is PCI class `0x048000` (Multimedia Controller), not `0x040300` (HD Audio). It speaks no HDA verbs; its PDM decimator and DMA engine are programmed directly via ACP MMIO registers (`ACP_WOV_PDM_ENABLE`, `ACP_WOV_PDM_DMA_ENABLE`, `ACP_WOV_RX_RINGBUFADDR`, `ACP_WOV_RX_RINGBUFSIZE`, `ACP_WOV_RX_INTR_WATERMARK_SIZE`, `ACP_WOV_PDM_DECIMATION_FACTOR`, `ACP_WOV_CLK_CTRL`).
- **ACP generation matters:** Revision `0x63` is **ACP 6.3 (Pink Sardine / Phoenix / Hawk Point)**, driven by Linux `sound/soc/amd/ps/` (`snd_pci_acp6x` / `snd_acp63`), *not* the older Rembrandt ACP 6.0 `sound/soc/amd/yc/` register map (although the WOV PDM DMA block shares similar concepts, register offsets, PGFSM power-gating sequence, and `ACP_PIN_CONFIG` enumeration differ).
- **ACPI Discovery (`_CRS` / `ACP_PIN_CONFIG` / `WOV`):** On Linux `pci-ps.c`, the driver reads `ACP_PIN_CONFIG` (MMIO `0x1440`) and ACPI `_ADR` / SoundWire / PDM child descriptors (`HDA0`, `I2SC`, `SDWC`, `SDWS`, `USBS` seen in our live `IOACPIPlane` audit) to confirm whether PDM DMIC is active on the board before instantiating the `acp_ps_pdm_dma` platform device. Notice `ALC257` Layout 7 still publishes an `imic` (`NID 0x12`) HDA engine in macOS, but on ThinkBook 16 G6+ AHP `NID 0x12` is electrically unconnected (the MEMS mics terminate on `ACP` PDM pins), so macOS shows an "Internal Microphone" device that records silence.

#### Open-Source macOS Landscape & Engineering Options
There is currently **no upstream open-source macOS kext** for AMD ACP 6.x PDM capture (nor Intel SST/SOF DMIC on Hackintosh):

| Option | Effort | Risk | Audio Quality / UX | Verdict |
|---|---|---|---|---|
| **A. Workaround: USB-C/USB-A Mic, Bluetooth HFP/LE, or 3.5mm TRRS Headset Mic** | Zero code (docs + `AppleALC` jack-mic validation) | Zero kernel risk | Full duplex, immediate | **Recommended default today** |
| **B. Standalone Open-Source `ACP63PDMAudio.kext` (`IOAudioDevice` + `IOAudioEngine`)** | High (4–8 engineer-weeks + careful hardware bringup) | Medium–High (ACP PGFSM power-gating, S0ix/S3 resume hangs, DMA IOMMU/DART coherence, AMFI/AuxKC signing) | Native built-in array mic (48 kHz / 16-bit or 24-bit stereo PCM) | **Feasible Phase 4 R&D track** (strictly isolated from `PhxBringup`/`PhxAccel`) |
| **C. Userspace DriverKit (`AudioDriverKit`) + PCI DriverKit** | High + blocked | Blocked without Apple PCI DriverKit entitlements | N/A | **Not viable on Hackintosh** |

**Concrete Architecture if Option B (`ACP63PDMAudio.kext`) is pursued:**
1. **PCI Match:** `IOPCIDevice` matching `0x15e21022` gated strictly on `revision-id == 0x63` (ACP 6.3) and `ACP_PIN_CONFIG` confirming PDM presence (fail-closed if SoundWire-only or unconfigured).
2. **Power & Reset Sequence (from Linux `acp63_init` / `acp63_power_on`):** Un-gate ACP via `ACP_PGFSM_CONTROL` / `ACP_PGFSM_STATUS`, assert/de-assert `ACP_SOFT_RESET`, unmask `ACP_EXTERNAL_INTR_ENB` + `ACP_EXTERNAL_INTR_CNTL` for `PDM_DMA_STAT`.
3. **DMA & `IOAudioEngine` Ring Buffer:** Allocate physically contiguous (or 4 KiB scatter-gather PTE-mapped into `ACP_SRBM_Targ_Id` / `ACP_DMA_PTE` space) circular capture buffer via `IOBufferMemoryDescriptor::inTaskWithPhysicalMask(..., kIODirectionIn)` and expose a single `IOAudioStream` (input, 48 kHz, 2-ch, S16_LE / S32_LE). Program `ACP_WOV_RX_RINGBUFADDR`, `ACP_WOV_RX_RINGBUFSIZE`, `ACP_WOV_RX_INTR_WATERMARK_SIZE`, `ACP_WOV_PDM_DECIMATION_FACTOR`, and `ACP_WOV_PDM_NO_OF_CHANNELS`.
4. **Timestamping & Wake Safety:** On MSI interrupt, call `takeTimeStamp()` on ring wrap and clear `ACP_EXTERNAL_INTR_STAT`. Implement `setPowerState()` to stop PDM DMA cleanly before sleep and re-run `acp63_init()` on wake (preventing ACP clock/PGFSM wedges that block S0ix or panic on resume).

---

### 3.2 Domain 2: Analog HDA Speakers & 3.5mm Headset Jack (`AppleALC` / `SimpleHDA`)

#### Live Audit Findings on `HDEF` (`1022:15e3` -> Realtek `ALC257`)
- **Codec:** `IOHDACodecVendorID = 0x10ec0257` (Realtek ALC257, rev `0x00100001`, codec address `0`).
- **macOS 26 Tahoe Stack:** Because macOS 26 removed stock `AppleHDA.kext`, the host loads **both** `as.vit9696.AppleALC (1.9.9)` and `cn.laobamac.SimpleHDA (1.0.1)` alongside restored `AppleHDA`.
- **Property Conflict Identified (`HDEF_LAYOUT_ID_MISMATCH`):**
  - `HDEF` carries **both** `layout-id = 0x07` (`<07000000>`) and `alc-layout-id = 0x0b` (`<0b000000>`, decimal 11).
  - `AppleHDACodecGeneric` actually loaded **`LayoutID = 7`** (`"MacPeet - Realtek ALC257 for Lenovo T480"`), with `WakeVerbReinit = true`, `alc-pinconfig-status = true`, `alc-sleep-status = false`.
- **Active Boot Verbs (17 verbs decoded from `BootConfigData`):**
  - `NID 0x12`: Internal DMIC (`0x90a60020`) — configured by Layout 7, but electrically unattached on ACP-DMIC ThinkBook 16 G6+ AHP.
  - `NID 0x14`: Internal Speakers (`0x90170050`) + EAPD enable verb `0x01470c02` (repeated in `ConfigData` for wake re-init).
  - `NID 0x19`: External / Headset Mic (`0x00811030`) — exposed as `line` ("Line In") rather than combo-jack headset mic switching (`emic`), which can require manual input selection or lose TRRS CTIA mic bias depending on combo-jack verb support.
  - `NID 0x21`: Headphone Out (`0x00211060`) — jack-sense auto-switch with `NID 0x14`.

#### Immediate Improvement Levers (No Custom Kext Needed)
1. **Reconcile `layout-id` vs `alc-layout-id`:** Remove the contradictory `alc-layout-id=11` (or explicitly benchmark candidate ALC257 layouts in `AppleALC`, e.g., Lenovo-specific layouts such as `7`, `11`, `18`, `86`, `96`, `99`, `100`, `101` — testing one variable at a time) to verify:
   - Automatic speaker <-> headphone jack-sense switching on `NID 0x21`.
   - 3.5mm TRRS combo-jack headset microphone bias & capture on `NID 0x19` (critical because ACP internal DMIC is unavailable).
   - Post-sleep EAPD speaker restore (`ConfigData = 01470c02`, `WakeVerbReinit = true`, checking whether `alc-sleep-status` requires `ALCPlugFix` / `ComboJack` or a Lenovo ALC257 layout with proper COEF verbs for CTIA headset detection).
2. **Optional EQ / DSP Polish:** Userspace CoreAudio AU/HAL EQ (e.g., eqMac / BlackHole + AU) can compensate for un-tuned laptop speaker acoustics without kernel changes, since Windows Dolby/SmartAmp tuning lives in APO/DSP software rather than HDA verbs.

---

### 3.3 Domain 3: DCN 3.1.4 HDMI / USB-C DP Audio (Azalia `1002:1640` & AFMT)

#### Why HDMI / DP Audio Is Currently Inactive (Three Coupled Gaps)
Our live + codebase audit reveals three independent layers that must all align before macOS CoreAudio sees an HDMI or USB-C DisplayPort audio endpoint:

1. **PCI / `AppleHDAController` Binding Gap (`HDAU` `1002:1640`):**
   - On the live host, `GP17/HDAU` (`1002:1640`, class `0x040300`) has **zero child drivers attached**.
   - While `GP17/VGA` and `GP17/HDEF` both carry `hda-gfx = "onboard-1"`, **`GP17/HDAU` is missing `hda-gfx`**! In macOS (`AppleHDAController` + `AppleALC` / `WhateverGreen`), matching `hda-gfx` across the GPU (`VGA`) and its companion audio function (`HDAU`) is required to associate the HDA HDMI/DP codec (`0x1002:0xaa01`) with the display framebuffer connectors.
   - Furthermore, `AppleHDAController` / `AppleALC` must recognize AMD controller PCI ID `1002:1640` (Rembrandt/Phoenix/Hawk Point Azalia) — in Acidanthera `AppleALC`, `1002:1640` support and `AppleHDAController` matching/renaming (`HDAU` + `hda-gfx`) must be verified explicitly because stock macOS `AppleHDAController` only whitelists Apple-shipped AMD dGPU audio IDs unless patched by `AppleALC`.
2. **Framebuffer / `IOFramebuffer` Connector Metadata Gap (`PhxAccel`):**
   - `PhxAMDFB` currently registers only **one** framebuffer (`IOFBDependentIndex = 0`, `kIOConnectionBuiltIn` eDP panel).
   - `AppleHDADriver` / `AppleHDAController` queries the companion framebuffer's `connector-type` (e.g., `0x00000400` DisplayPort, `0x00000800` HDMI), `av-signal-type`, and `IOFBDependentIndex` (and listens for display hotplug / ELD presence notifications) to expose HDMI/DP audio streams in CoreAudio.
3. **DCN 3.1.4 Hardware AFMT / Azalia Register Programming Gap (`PhxAccel` / `src/amd/`):**
   - Even if `AppleHDAController` binds `1002:1640` and discovers the internal AMD HDA codec (`0x1002:0xaa01`), **no audio packets will reach the monitor** until the display driver (`PhxAccel`) programs the DCN 3.1.4 `AZALIA` + `AFMT` + `DCCG` audio pipeline (mirrored from Linux `drivers/gpu/drm/amd/display/dc/dce/dce_audio.c`, `dcn30/dcn30_afmt.c`, `dio/dcn314/dcn314_dio_stream_encoder.c`, and `dccg/dcn314/dcn314_dccg.c`):
     - **Endpoint Discovery & Pin-to-Stream Association:** Map active external `DIG` stream encoder (`DIG1..DIG4`) to an `AZALIA` audio endpoint (`AZF0ENDPOINT0..n`).
     - **ELD (EDID-Like Data) Injection (`AZALIA_F0_CODEC_ENDPOINT_INDEX/DATA`):** Write the monitor's CEA-861 Short Audio Descriptors (SADs), speaker allocation block, and `ELD_VALID` + `AUDIO_ENABLED` bits (`AZ_HOT_PLUG_STATUS`) into the Azalia codec register space so `AppleHDAController` receives an unsolicited HDA jack-present response and reads valid sample rates / channel counts.
     - **Audio DTO / Clocking (`DCCG` `AUDIO_DTO_SOURCE` / `DENTIST` / `AUDIO_DTO0_MODULO` & `PHASE`):** Program the DCN 3.1.4 audio DTO clock (24 MHz reference / `dprefclk` -> 24.576 MHz / 22.5792 MHz family) and HDMI ACR (`HDMI_ACR_PACKET_CONTROL`, `HDMI_ACR_32/44/48_0/1` N & CTS values for the active pixel clock) or DP Audio M/N (`DP_SEC_AUD_N`, `DP_SEC_TIMESTAMP`).
     - **AFMT Packetization & Stream Enable:** Set `AFMT_AUDIO_CLOCK_EN = 1` (already listed in `phx_dcn314_prog_regs.h:278`), `AFMT_AUDIO_SRC_CONTROL` (select Azalia endpoint), `AFMT_60958_0/1/2` channel status, `AFMT_AUDIO_PACKET_CONTROL` (`AFMT_AUDIO_SAMPLE_SEND = 1`), `HDMI_AUDIO_PACKET_CONTROL` / `DP_SEC_CNTL` (`DP_SEC_ASP_ENABLE = 1`, `DP_SEC_AIP_ENABLE = 1`, `DP_SEC_STREAM_ENABLE = 1`), and `AFMT_AUDIO_INFO_UPDATE = 1`.
     - **Teardown on Unplug / Blank / Sleep:** Clear `ELD_VALID` and `AUDIO_SAMPLE_SEND` before disabling the `DIG` stream encoder to avoid HDA codec timeouts or `AppleHDAController` hangs during hot-unplug or sleep.

```
[CoreAudio] -> [AppleHDA / AppleHDAController] -> [PCI 1002:1640 HDAU (Codec 1002:aa01)]
                                                              | (Internal Azalia Bus)
                                                              v
[PhxAccel Multi-Pipe DCN 3.1.4] --(ELD + N/CTS + AFMT_SRC)--> [AZF0ENDPOINT -> AFMTn -> DIGn (HDMI/DP)] -> [External Display]
```

**Dependency Ordering:** HDMI/DP audio **must be co-developed with or sequenced immediately after** external HDMI/USB-C DP multi-pipe modesetting in `PhxAccel` (tracked under external display roadmap). Attempting to force-bind `HDAU` before `PhxAMDFB` drives an external `DIG` pipe yields at best a silent/unplugged codec node.

---

### 3.4 Domain 4: USB4 / Type-C Port Topology & Hotplug/Wake Stability

#### Live XHCI & USB4 Audit Summary
The host maps **13 USB ports** cleanly across **4 active XHCI controllers** using `USBToolBox.kext (1.2.0)` (all per-controller counts are well below macOS's 15-port-per-controller XHCI limit):

| Controller | PCI ID | Role | Port Count | Mapped Ports & `UsbConnector` Types | Live Observations |
|---|---|---|---|---|---|
| `XHC0` | `1022:15b9` | APU USB 3.1/3.2 | 7 | `HS01(3)+SS01(3)`, `HS02(3)+SS02(3)`, `HS03(0)`, `HS04(255)`, `HS05(255)` | Type-A ports + internal BT (`HS05`, `0x8087:0x0032`). Clean companion pairing. |
| `XHC1` | `1022:15ba` | APU USB 3.1/3.2 | 2 | `HS01(255)` + `SS01(3)` | **Asymmetry found:** `HS01` (Internal Camera, type `255`) lists `SS01` (Type-A, type `3`) as its USB 3.x companion. |
| `XHC3` | `1022:15c0` | USB4/Type-C Port 0 | 2 | `HS01(9)+SS01(9)` | Type-C + Switch (`UsbConnector=9`), `UsbHostControllerUSB4LPMPolicy=1`, `kUSBSleepSupported=true`. |
| `XHC4` | `1022:15c1` | USB4/Type-C Port 1 | 2 | `HS01(9)+SS01(9)` | Type-C + Switch (`UsbConnector=9`), `UsbHostControllerUSB4LPMPolicy=1`, `kUSBSleepSupported=true`. |
| `XHC2` | `1022:14ec` | Dummy function | 0 | — | Class `0x130000` (PCIe dummy function); ACPI `RHUB/PRT1/PRT2` unused (`_STA=-1`). |
| `NHI1` | `1022:1669` | USB4 Host Router | — | Class `0x0c0340` | **Unbound** (no macOS driver). |
| `GP12` | `1022:14ef` | USB4 PCIe Root Port | — | `IOPCI2PCIBridge` | Empty bridge for USB4 PCIe tunneling (`SWUS` in ACPI). |

Power & Type-C ACPI findings:
- **`USBX` / `AppleUSBHostResources`:** Active with `kUSBSleepPowerSupply = 5100`, `kUSBSleepPortCurrentLimit = 2100`, `kUSBWakePowerSupply = 5100`, `kUSBWakePortCurrentLimit = 2100` (appropriate for MacBookPro16,1 SMBIOS).
- **`UBTC` (`PNP0CA0` — ACPI UCSI Type-C Connector Interface):** Present (`_STA = 15`) with two connector children `CR01` and `CR02`, but macOS has no native ACPI UCSI driver — Type-C orientation, Power Delivery (PD), and DP Alt-Mode muxing are handled autonomously by the platform EC / PD controller firmware.

#### USB4 / Type-C Risks & Best Practices
1. **Why `NHI1` (`1022:1669`) Is Unbound & What Still Works:**
   - macOS's `AppleThunderboltNHI` / `IOThunderboltFamily` targets Intel Alpine/Titan/Maple Ridge and Apple Silicon Thunderbolt/USB4 controllers and relies on Intel-specific mailbox/DROM/ACPI `_DSM` contracts. AMD Pink Sardine (`1022:1669`) implements the standard USB4 Host Interface (HCI) Connection Manager model (driven by Linux `drivers/thunderbolt/nhi.c` + `usb4.c`), which macOS does not natively match.
   - **What works today without `NHI1`:** USB 2.0 / USB 3.2 Gen 2 (10 Gbps) on both Type-C ports via `XHC3`/`XHC4`, USB-PD charging via EC/PD firmware, and firmware-negotiated DP Alt-Mode physical lane switching (once `PhxAccel` supports external DCN pipes).
   - **What does NOT work without an OS USB4 Connection Manager:** Dynamic USB4 40 Gbps / Thunderbolt 3/4 PCIe tunneling (`GP12` hotplug for eGPUs, TB NVMe enclosures, or TB docks relying on PCIe tunneling) and DisplayPort tunneling over USB4 fabric.
   - **Safety warning:** Do **not** force-spoof Intel NHI PCI IDs onto `1022:1669` — mismatched mailbox registers cause kernel panics or hang sleep transitions.
2. **Sleep / Wake & Hotplug Disconnect Risks:**
   - **USB4 LPM vs. Sleep (`UsbHostControllerUSB4LPMPolicy = 1`):** `XHC3`/`XHC4` sit under `GP19` alongside unbound `NHI1`. If `NHI1` or `GP12` fails to transition cleanly to D3hot/D3cold during S3/S0ix sleep, or if the EC/PD firmware resets the Type-C mux on wake, `XHC3`/`XHC4` devices can transiently disconnect ("Disk Not Ejected Properly").
   - **`XHC1` Companion Asymmetry (`HS01=255` vs `SS01=3`):** Mixing `Internal (255)` on `HS01` with `Type-A (3)` on its `SS01` companion can cause `AppleUSBXHCIPCI` power-state ambiguity during wake. Verify whether `XHC1/SS01` is physically routed to a real USB-A port or unused; if unused, disable it in `UTBMap` / ACPI `_UPC`; if routed to a real port, ensure its true HS companion is mapped properly.
   - **ACPI `_UPC` / `_PLD` & `USBMap` Best Practices:**
     - Keep per-controller port count strictly `<= 15` (currently 7, 2, 2, 2 — safe).
     - Mark internal always-connected peripherals (Bluetooth `XHC0/HS05`, Webcam `XHC1/HS01`, Fingerprint/IR if present) strictly as `UsbConnector = 255` (`_UPC` connectable=0xFF / non-removable) so macOS excludes them from external eject/wake power cycling.
     - Mark muxed reversible Type-C ports (`XHC3`, `XHC4`) strictly as `UsbConnector = 9` (Type-C + Sw) so macOS pairs HS/SS companions under one logical port.
     - Keep `SSDT-USBX` active (providing `kUSBSleepPortCurrentLimit >= 2100`, `kUSBSleepPowerSupply >= 5100`) and avoid `USBInjectAll` or XHCI port-limit patches.
     - Keep `GPRW` / `_PRW` instant-wake patches scoped strictly to controllers that spuriously wake from sleep (audit `pmset -g log | grep Wake` before patching `_PRW` so intentional USB keyboard/mouse wake is preserved).

---

## 4. Phased Engineering Roadmap

Each phase is strictly ordered by dependency, risk, and user impact, and respects all NullArc safety invariants (`kKextBuild = 36`, offline-first validation, single-variable hardware trials, zero unapproved EFI/AuxKC/ACPI mutations).

### Phase 1 — Diagnostics, Documentation & Safe Config Hygiene (Current PR + Immediate Follow-ups)
- **Deliverables (Complete in this PR):**
  - Read-only sanitized audit CLI: [`tools/audit_peripherals_audio_usb4.py`](../tools/audit_peripherals_audio_usb4.py)
  - Offline unit tests & PII scrubber suite: [`tests/test_audit_peripherals_audio_usb4.py`](../tests/test_audit_peripherals_audio_usb4.py)
  - Architecture & roadmap reference: `docs/PERIPHERALS-AUDIO-USB4-ROADMAP.md`
- **Owner-Authorized Follow-up Checks (Single-Variable Trials):**
  1. Reconcile `HDEF` `layout-id=7` vs `alc-layout-id=11` in OpenCore config; verify 3.5mm TRRS headset mic capture (`NID 0x19`) and post-wake speaker audio (`NID 0x14` EAPD).
  2. Audit physical mapping of `XHC1/SS01` vs `XHC1/HS01` (internal camera) and run a read-only sleep/wake USB persistence soak (`pmset -g log`) with a test USB-C drive on `XHC3` and `XHC4`.
  3. Document recommended USB-C/BT/TRRS microphone workarounds in user-facing HCL/install docs so users understand why the ACP array mic is silent.

### Phase 2 — DCN 3.1.4 HDMI / USB-C DP Audio (Co-Scheduled with Multi-Pipe External Display)
- **Prerequisite:** External HDMI / USB-C DP video modesetting and multi-pipe `PhxAMDFB` (`IOFBDependentIndex >= 1`) in `PhxAccel`.
- **Milestones:**
  - **2A (Offline Register & ELD Model):** Add pure-C++/C11 DCN 3.1.4 `AZALIA` + `AFMT` + `DCCG` audio register planner (`src/amd/phx_dcn314_audio.h`) covering ELD block assembly from CEA-861 EDID extension blocks, HDMI ACR N/CTS table (32/44.1/48/96/192 kHz across standard TMDS pixel clocks), DP audio M/N, and AFMT enable/disable sequencing — 100% unit-tested offline.
  - **2B (`PhxAMDFB` Connector Metadata):** Expose per-pipe `connector-type` (`0x00000400` DP / `0x00000800` HDMI), `av-signal-type`, `hda-gfx`, and hotplug ELD update notifications on external `PhxAMDFB` instances (leaving built-in eDP pipe 0 untouched).
  - **2C (`HDAU` `1002:1640` Binding):** Inject matching `hda-gfx = "onboard-1"` on `GP17/HDAU@1` and validate `AppleALC` controller recognition for `1002:1640` so `AppleHDAController` binds codec `0x1002:0xaa01`.
  - **2D (Authorized Hardware Acceptance):** Verify 48 kHz stereo PCM playback over HDMI and USB-C DP Alt-Mode, clean audio handoff on hotplug/unplug, and zero `AppleHDAController` hangs across sleep/wake.

### Phase 3 — USB4 / Type-C Power & Sleep Resilience Hardening
- **Milestones:**
  - **3A:** Establish standardized `USBMap` / `UTBMap` validation rules in `audit_peripherals_audio_usb4.py` across multiple Phoenix/Hawk Point laptops (extending PCI IDs for dual-NHI `1022:1668`/`1022:1669` and Strix Point XHCI controllers).
  - **3B:** Characterize `NHI1` (`1022:1669`) and `GP12` (`1022:14ef`) PCI power-state transitions (`D0 -> D3hot/D3cold`) across S0ix/S3 sleep; determine whether an optional minimal ACPI `_DSM` or `D3` power-management helper (without attaching `AppleThunderboltNHI`) improves idle battery draw and eliminates USB-C dock wake disconnects.

### Phase 4 — Research Track: Standalone `ACP63PDMAudio.kext` (Optional Long-Horizon)
- **Strict Isolation Rule:** Must be developed as a completely separate, opt-in kext (`IOAudioDevice` + `IOAudioEngine`) with **zero coupling** to `PhxBringup`, `PhxAccel`, or `NVMTLDriver.bundle`.
- **Milestones:**
  - **4A (Offline Register & DMA Model):** Port ACP 6.3 (`rev 0x63`) PGFSM power-on, `ACP_PIN_CONFIG` detection, PDM decimator config, and 4 KiB PTE ring-buffer DMA descriptor math from Linux `sound/soc/amd/ps/` (preserving GPL-2.0/MIT license boundaries) with ASan/UBSan unit tests.
  - **4B (Read-Only MMIO Probe):** Authorized read-only probe of `1022:15e2` BAR0 (`ACP_PIN_CONFIG`, `ACP_PGFSM_STATUS`) to verify PDM clock/channel topology on reference hardware before writing any DMA register.
  - **4C (Prototype Capture & Sleep Soak):** Bring up 48 kHz stereo PCM capture into macOS CoreAudio, verify gain/DC-offset quality, and validate 20+ sleep/wake cycles without PGFSM/clock wedges.
  - **Out of Scope (Explicit):** Native macOS USB4 Connection Manager for AMD `1022:1669` (PCIe tunneling / eGPU / TB3-4 hotplug). Implementing a full USB4 fabric Connection Manager + PCIe hotplug enumerator in XNU is multi-quarter complexity with very high kernel-stability risk and minimal return compared to native USB 3.2 Gen 2 + DP Alt-Mode.

---

## 5. References (Public Specifications & Upstream Drivers)

- **NullArc Codebase:**
  - [`src/amd/phx_dcn314_hdmi.h`](../src/amd/phx_dcn314_hdmi.h) — DCN 3.1.4 HDMI stream encoder (currently audio-disabled)
  - [`src/amd/phx_dcn314_prog_regs.h`](../src/amd/phx_dcn314_prog_regs.h) — DCN 3.1.4 DIG0/AFMT0 register field definitions
  - [`src/phxaccel/accel/phxfb.cpp`](../src/phxaccel/accel/phxfb.cpp) — `PhxAMDFB` single-pipe built-in connector implementation
  - [`docs/HARDWARE-GENERALIZATION-ARCH.md`](HARDWARE-GENERALIZATION-ARCH.md) — Multi-GPU / RDNA 3 generalization architecture
- **Linux Kernel Upstream Reference Drivers:**
  - `drivers/gpu/drm/amd/display/dc/dce/dce_audio.c`, `dcn30/dcn30_afmt.c`, `dio/dcn314/dcn314_dio_stream_encoder.c`, `dccg/dcn314/dcn314_dccg.c` (DCN 3.1.4 AFMT / Azalia ELD / Audio DTO)
  - `sound/soc/amd/ps/pci-ps.c`, `sound/soc/amd/ps/ps-pdm-dma.c`, `sound/soc/amd/ps/acp63.h` (ACP 6.3 Pink Sardine / Phoenix / Hawk Point PDM DMIC)
  - `sound/soc/amd/yc/` (ACP 6.0 Rembrandt comparison)
  - `drivers/thunderbolt/nhi.c`, `drivers/thunderbolt/usb4.c` (AMD Pink Sardine USB4 Host Interface)
- **Hackintosh / Open-Source macOS References:**
  - Acidanthera `AppleALC` (`Resources/ALC257`, `Controllers.plist` AMD `1002:1640` / `1022:15e3`)
  - Acidanthera `WhateverGreen` (`hda-gfx` / digital audio connector properties)
  - `USBToolBox` / `UTBMap` & ACPI 6.x `_UPC` / `_PLD` specification
