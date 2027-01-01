# Makefile for AMD RDNA 3 (Radeon 780M) macOS Driver Project

CXX ?= clang++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror -O2
INCLUDES = -Isrc -Isrc/amd -Isrc/uapi -Isrc/winsys

TEST_BIN_DIR = build/tests
# Item 315 stage 3C: pure-C pipeline-shape contracts, production runtime adapter and
# shape-reject -> legacy NVMTL_G2_FB_* mapper linked with the Native Render G2 runtime.
G2_SHAPE_SRCS = \
        src/nmplugin/nvmtl_g2_pipeline_shape.c \
        src/nmplugin/nvmtl_g2_backend_ops.c \
        src/nmplugin/nvmtl_g2_runtime_adapter.c \
        src/nmplugin/nvmtl_g2_shape_fb_map.c
G2_SHAPE_HDRS = \
        src/nmplugin/nvmtl_g2_pipeline_shape.h \
        src/nmplugin/nvmtl_g2_backend_ops.h \
        src/nmplugin/nvmtl_g2_runtime_adapter.h \
        src/nmplugin/nvmtl_g2_shape_fb_map.h
TESTS = $(TEST_BIN_DIR)/test_rdna3_discovery_uma \
        $(TEST_BIN_DIR)/test_rdna3_vcn_firmware \
        $(TEST_BIN_DIR)/test_phx_vcn_queue \
        $(TEST_BIN_DIR)/test_phx_vcn40 \
        $(TEST_BIN_DIR)/test_phx_vcn_msg \
        $(TEST_BIN_DIR)/test_phx_vcn_session \
        $(TEST_BIN_DIR)/test_phx_bitstream \
        $(TEST_BIN_DIR)/test_phx_h264_parser \
        $(TEST_BIN_DIR)/test_phx_h264_vcn \
        $(TEST_BIN_DIR)/test_phx_h264_pipeline \
        $(TEST_BIN_DIR)/test_phx_hevc_parser \
        $(TEST_BIN_DIR)/test_phx_hevc_vcn \
        $(TEST_BIN_DIR)/test_phx_hevc_pipeline \
        $(TEST_BIN_DIR)/test_phx_vcn_vram_device \
        $(TEST_BIN_DIR)/test_rdna3_ip_dcn \
        $(TEST_BIN_DIR)/test_rdna3_ucode \
        $(TEST_BIN_DIR)/test_r3n_abi \
        $(TEST_BIN_DIR)/test_surf_share_client \
        $(TEST_BIN_DIR)/test_surf_share_hello_decode \
        $(TEST_BIN_DIR)/test_surf_share_publish \
        $(TEST_BIN_DIR)/test_nvmtl_publish \
        $(TEST_BIN_DIR)/test_surf_share_renegotiate \
        $(TEST_BIN_DIR)/test_surf_share_two_phase \
        $(TEST_BIN_DIR)/test_phx_surf_provider \
        $(TEST_BIN_DIR)/test_mesa_nominate \
        $(TEST_BIN_DIR)/test_mesa_shared_noexec \
        $(TEST_BIN_DIR)/test_surf_export_span \
        $(TEST_BIN_DIR)/test_phx_topology \
        $(TEST_BIN_DIR)/test_phx_dcn_zerocopy \
        $(TEST_BIN_DIR)/test_phx_dcn_home \
        $(TEST_BIN_DIR)/test_phx_dcn_handoff \
        $(TEST_BIN_DIR)/test_phx_10bit_sdr \
        $(TEST_BIN_DIR)/test_phx_panel_size \
        $(TEST_BIN_DIR)/test_phx_drr_refresh \
        $(TEST_BIN_DIR)/test_phx_otg_vbl_pll \
        $(TEST_BIN_DIR)/test_phx_zc_async \
        $(TEST_BIN_DIR)/test_phx_zc_async_tsan \
        $(TEST_BIN_DIR)/test_phx_dcn_cursor \
        $(TEST_BIN_DIR)/test_phx_backlight_power \
        $(TEST_BIN_DIR)/test_phx_uma_pool \
        $(TEST_BIN_DIR)/test_phx_telemetry \
        $(TEST_BIN_DIR)/test_build34_dcn_page_layout \
        $(TEST_BIN_DIR)/test_build34_dcn_flip_readback \
        $(TEST_BIN_DIR)/test_nmplugin_video_decode_gate \
        $(TEST_BIN_DIR)/test_nmplugin_packed_yuv422 \
        $(TEST_BIN_DIR)/test_nmplugin_cache_integrity \
        $(TEST_BIN_DIR)/test_native_isa_cache \
        $(TEST_BIN_DIR)/test_nmplugin_app_profile \
        $(TEST_BIN_DIR)/test_nmplugin_desc_array \
        $(TEST_BIN_DIR)/test_nmplugin_tess_synth \
        $(TEST_BIN_DIR)/test_nmplugin_srgb_storage_compat \
        $(TEST_BIN_DIR)/test_native_compute_backend \
        $(TEST_BIN_DIR)/test_native_compute_zerocopy \
        $(TEST_BIN_DIR)/test_air_nir_loader \
        $(TEST_BIN_DIR)/test_air_nir_isa_cache \
        $(TEST_BIN_DIR)/test_air_decode_bitstream \
        $(TEST_BIN_DIR)/test_air_decode_semantic \
        $(TEST_BIN_DIR)/test_phx_smu_pm \
        $(TEST_BIN_DIR)/test_build34_bo_handle_dup \
        $(TEST_BIN_DIR)/test_security_hardening \
        $(TEST_BIN_DIR)/test_smcphx \
        $(TEST_BIN_DIR)/test_native_device_cmdsched \
        $(TEST_BIN_DIR)/test_native_icb_query \
        $(TEST_BIN_DIR)/test_native_core_runtime \
        $(TEST_BIN_DIR)/test_native_argbuf_funcconst \
        $(TEST_BIN_DIR)/test_native_metal_bus

.PHONY: all test clean kext fixtures

all: test

$(TEST_BIN_DIR):
	mkdir -p $(TEST_BIN_DIR)

$(TEST_BIN_DIR)/test_phx_topology: tests/test_phx_topology.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

$(TEST_BIN_DIR)/test_phx_smu_pm: tests/test_phx_smu_pm.cpp src/amd/phx_smu_pm.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/amd $< -o $@

$(TEST_BIN_DIR)/test_phx_dcn_zerocopy: tests/test_phx_dcn_zerocopy.cpp src/phxaccel/accel/phx_dcn_zerocopy.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $< -o $@

$(TEST_BIN_DIR)/test_phx_dcn_handoff: tests/test_phx_dcn_handoff.cpp src/phxaccel/accel/phx_dcn_handoff.h src/phxaccel/accel/phx_dcn_zerocopy.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(TEST_BIN_DIR)/test_phx_dcn_home: tests/test_phx_dcn_home.cpp src/phxaccel/accel/phx_dcn_home.h src/phxaccel/accel/phx_dcn_zerocopy.h src/phxaccel/accel/phx_iop_copy.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(TEST_BIN_DIR)/test_phx_10bit_sdr: tests/test_phx_10bit_sdr.cpp \
        src/amd/phx_dcn314_deepcolor.h src/phxaccel/accel/phxfb_10bit.h \
        src/phxaccel/accel/nvrm-agdc-k5.h src/phxaccel/accel/phx_dcn_zerocopy.h \
        src/phxaccel/accel/phx_dcn_handoff.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc -Isrc/amd $< -o $@

$(TEST_BIN_DIR)/test_phx_panel_size: tests/test_phx_panel_size.cpp \
        src/phxaccel/accel/phx_panel_size.h src/phxaccel/accel/phx_panel_timing.h \
        src/common/phx_machine_quirks.h src/common/phx_machine_quirks.c | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -fno-sanitize-recover=all \
	        -Isrc/common -c src/common/phx_machine_quirks.c -o $(TEST_BIN_DIR)/phx_machine_quirks_panel.o
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all \
	        -Isrc/phxaccel/accel $< $(TEST_BIN_DIR)/phx_machine_quirks_panel.o -o $@

$(TEST_BIN_DIR)/test_phx_drr_refresh: tests/test_phx_drr_refresh.cpp \
        src/phxaccel/accel/phx_drr_refresh.h src/phxaccel/accel/phx_hidpi_modes.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all \
	        -Isrc/phxaccel/accel $< -o $@

$(TEST_BIN_DIR)/test_phx_otg_vbl_pll: tests/test_phx_otg_vbl_pll.cpp \
        src/phxaccel/accel/phx_otg_vbl_pll.h src/phxaccel/accel/phx_dcn_cursor.h \
        src/phxaccel/accel/phx_zc_async.h src/phxaccel/nvrm_vram_abi.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all \
	        -Isrc/phxaccel/accel -Isrc/phxaccel $< -o $@

.PHONY: test-display
test-display: $(TEST_BIN_DIR)/test_phx_panel_size $(TEST_BIN_DIR)/test_phx_drr_refresh $(TEST_BIN_DIR)/test_phx_otg_vbl_pll
	./$(TEST_BIN_DIR)/test_phx_panel_size
	./$(TEST_BIN_DIR)/test_phx_drr_refresh
	./$(TEST_BIN_DIR)/test_phx_otg_vbl_pll
	python3 -B tests/test_display_override.py
	python3 -B tests/test_phxfb_display_size_drr_wiring.py
	python3 -B tests/test_edp0_120hz_dml.py

$(TEST_BIN_DIR)/test_phx_zc_async: tests/test_phx_zc_async.cpp src/phxaccel/accel/phx_zc_async.h src/phxaccel/nvrm_vram_abi.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc $< -o $@

$(TEST_BIN_DIR)/test_phx_m2_boot_policy: tests/test_phx_m2_boot_policy.cpp src/phxaccel/accel/phx_m2_boot_policy.cpp src/phxaccel/accel/phx_zc_policy.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $^ -o $@

$(TEST_BIN_DIR)/test_phx_zc_async_tsan: tests/test_phx_zc_async.cpp src/phxaccel/accel/phx_zc_async.h src/phxaccel/nvrm_vram_abi.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=thread -Isrc $< -o $@

$(TEST_BIN_DIR)/test_phx_dcn_cursor: tests/test_phx_dcn_cursor.cpp src/phxaccel/accel/phx_dcn_cursor.h src/phxaccel/accel/phx_dcn_zerocopy.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(TEST_BIN_DIR)/test_phx_backlight_power: tests/test_phx_backlight_power.cpp src/phxaccel/accel/phx_backlight_power.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all \
	        -DPHX_BACKLIGHT_PHXFB_SOURCE=\"$(CURDIR)/src/phxaccel/accel/phxfb.cpp\" $< -o $@

$(TEST_BIN_DIR)/test_phx_uma_pool: tests/test_phx_uma_pool.cpp src/phxbringup/PhxUmaPool.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/phxbringup $< -o $@

$(TEST_BIN_DIR)/test_phx_telemetry: tests/test_phx_telemetry.cpp src/phxbringup/PhxTelemetry.h src/phxaccel/accel/phx_telemetry_compat.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/phxbringup -Isrc/phxaccel/accel $< -o $@

$(TEST_BIN_DIR)/test_rdna3_discovery_uma: src/amd/rdna3_ip_discovery.cpp src/amd/rdna3_rebar_uma.cpp src/amd/rdna3_chip_profile.cpp tests/test_rdna3_discovery_uma.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

$(TEST_BIN_DIR)/test_rdna3_vcn_firmware: src/amd/rdna3_vcn_firmware.cpp src/amd/rdna3_vcn_firmware.h src/amd/rdna3_chip_profile.h tests/test_rdna3_vcn_firmware.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) src/amd/rdna3_vcn_firmware.cpp tests/test_rdna3_vcn_firmware.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_queue: tests/test_phx_vcn_queue.cpp src/phxbringup/PhxVcnQueue.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_vcn40: tests/test_phx_vcn40.cpp tests/phx_vcn40_expected.h src/amd/phx_vcn40.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_vcn_msg: tests/test_phx_vcn_msg.cpp tests/phx_vcn_msg_mesa.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(TEST_BIN_DIR)/test_phx_bitstream: tests/test_phx_bitstream.cpp src/vcn/phx_bitstream.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_h264_parser: tests/test_phx_h264_parser.cpp tests/phx_h264_sample_trace.h \
        src/vcn/phx_h264_parser.cpp src/vcn/phx_h264_parser.h src/vcn/phx_bitstream.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) -Itests \
        tests/test_phx_h264_parser.cpp src/vcn/phx_h264_parser.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_session: tests/test_phx_vcn_session.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) tests/test_phx_vcn_session.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp -o $@

$(TEST_BIN_DIR)/test_phx_h264_vcn: tests/test_phx_h264_vcn.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.h src/vcn/phx_vcn_session.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) tests/test_phx_h264_vcn.cpp src/vcn/phx_h264_vcn.cpp -o $@

$(TEST_BIN_DIR)/test_phx_h264_pipeline: tests/test_phx_h264_pipeline.cpp src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.cpp src/vcn/phx_h264_parser.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vcn_ring_transport.h src/phxbringup/PhxVcnQueue.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) tests/test_phx_h264_pipeline.cpp src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_vcn_ring_transport.cpp -o $@

$(TEST_BIN_DIR)/test_phx_hevc_parser: tests/test_phx_hevc_parser.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_bitstream.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) tests/test_phx_hevc_parser.cpp src/vcn/phx_hevc_parser.cpp -o $@

$(TEST_BIN_DIR)/test_phx_hevc_vcn: tests/test_phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.h src/vcn/phx_h264_vcn.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) tests/test_phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp -o $@

$(TEST_BIN_DIR)/test_phx_hevc_pipeline: tests/test_phx_hevc_pipeline.cpp src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_decoder.h src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vcn_ring_transport.h src/phxbringup/PhxVcnQueue.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) tests/test_phx_hevc_pipeline.cpp src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_vcn_ring_transport.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_vram_device: tests/test_phx_vcn_vram_device.cpp src/vcn/phx_vcn_vram_device.cpp src/vcn/phx_vcn_vram_device.h src/vcn/phx_video_decoder.cpp src/vcn/phx_video_decoder.h src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.cpp src/vcn/phx_h264_parser.h src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_decoder.h src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vcn_ring_transport.h src/phxbringup/PhxVcnQueue.h src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_decoder.h src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_vcn.h src/vcn/phx_vp9_parser.cpp src/vcn/phx_vp9_parser.h src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_decoder.h src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_vcn.h src/vcn/phx_av1_parser.cpp src/vcn/phx_av1_parser.h src/amd/phx_vcn40.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) tests/test_phx_vcn_vram_device.cpp src/vcn/phx_vcn_vram_device.cpp src/vcn/phx_video_decoder.cpp src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_parser.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_parser.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_ring_transport.cpp -o $@

build/vcnboot: tools/phxctl/vcnboot.cpp src/amd/phx_vcn40.h src/amd/rdna3_vcn_firmware.cpp src/amd/rdna3_vcn_firmware.h src/amd/rdna3_ucode_psp.h
	mkdir -p build
	$(CXX) $(CXXFLAGS) $(INCLUDES) tools/phxctl/vcnboot.cpp src/amd/rdna3_vcn_firmware.cpp -framework IOKit -framework CoreFoundation -o $@

build/vcndecode: tools/phxctl/vcndecode.cpp src/vcn/phx_vcn_vram_device.cpp src/vcn/phx_vcn_vram_device.h src/vcn/phx_video_decoder.cpp src/vcn/phx_video_decoder.h src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.cpp src/vcn/phx_h264_parser.h src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_decoder.h src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vcn_ring_transport.h src/vcn/phx_bitstream.h src/phxbringup/PhxVcnQueue.h src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_decoder.h src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_vcn.h src/vcn/phx_vp9_parser.cpp src/vcn/phx_vp9_parser.h src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_decoder.h src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_vcn.h src/vcn/phx_av1_parser.cpp src/vcn/phx_av1_parser.h src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp src/amd/phx_vcn40.h src/amd/phx_vcn_msg.h
	mkdir -p build
	$(CXX) $(CXXFLAGS) $(INCLUDES) tools/phxctl/vcndecode.cpp src/vcn/phx_vcn_vram_device.cpp src/vcn/phx_video_decoder.cpp src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_parser.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_parser.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_ring_transport.cpp -framework IOKit -framework CoreFoundation -o $@

# Phase 1 selector-23 acceptance workload: ObjC++/Metal + the production selector-23 C client. Its GPU/driver path
# is opt-in (`--live`); `make test-surface-accept` and tests/test_phx_surface_accept.py only run `--self-check`
# (pure logic + a CPU-fixture two-process Mach-port/IOSurface plumbing run), which needs no GPU and no kext.
build/phx_log_dump: tools/phx-log-dump/phx_log_dump.c | build
	clang -std=gnu11 -O2 -Wall -Wextra -Werror tools/phx-log-dump/phx_log_dump.c -framework IOKit -framework CoreFoundation -o $@

build/phx_surface_accept: tools/phx_surface_accept.mm tools/phx_publish_evidence.h tools/phx_warmup.h src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_client.cpp \
        src/uapi/phx_surf_share_c.h src/uapi/phx_surf_share_client.h src/uapi/phx_surf_span.h src/phxbringup/PhxNativeABI.h
	mkdir -p build
	$(CXX) -std=c++17 -O2 $(INCLUDES) -c src/uapi/phx_surf_share_c.cpp -o build/phx_ss_c.o
	$(CXX) -std=c++17 -O2 $(INCLUDES) -c src/uapi/phx_surf_share_client.cpp -o build/phx_ss_client.o
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Wno-deprecated-declarations -fobjc-arc $(INCLUDES) \
	    -c tools/phx_surface_accept.mm -o build/phx_surface_accept.o
	$(CXX) -framework Metal -framework Foundation -framework IOSurface -framework IOKit -framework CoreFoundation \
	    build/phx_surface_accept.o build/phx_ss_c.o build/phx_ss_client.o -o $@
	codesign --force --sign - $@

build/phx_publish_verdict: tools/phx_publish_verdict.cpp tools/phx_publish_evidence.h
	mkdir -p build
	$(CXX) -std=c++17 -O2 -Wall -Wextra -o $@ tools/phx_publish_verdict.cpp

build/phx_evidence_test: tools/phx_evidence_test.cpp tools/phx_publish_evidence.h tools/phx_warmup.h
	mkdir -p build
	$(CXX) -std=c++17 -O2 -Wall -Wextra -o $@ tools/phx_evidence_test.cpp

build/phx_roi_pattern: tools/phx_roi_pattern.mm
	mkdir -p build
	$(CXX) -std=c++17 -O2 -Wall -Wextra -fobjc-arc -framework Foundation -framework ImageIO -framework CoreGraphics \
	    -o $@ tools/phx_roi_pattern.mm

.PHONY: test-publish-evidence
test-publish-evidence: build/phx_evidence_test build/phx_publish_verdict build/phx_roi_pattern
	./build/phx_evidence_test
	./build/phx_publish_verdict --help >/dev/null

.PHONY: test-surface-accept
test-surface-accept: build/phx_surface_accept
	./build/phx_surface_accept --self-check
	python3 -B tests/test_phx_surface_accept.py

# The real-hardware two-phase producer: one PID/device/queue, gate-0 old texture retained, external gate-open
# handshake, gate-1 new texture with two generations. `--live` is opt-in and needs a GPU + the live gate; the
# default target and `make test-two-phase-producer` run only `--self-check` (pure CPU orchestration logic).
build/phx_two_phase_producer: tools/phx_two_phase_producer.mm
	mkdir -p build
	$(CXX) -std=c++17 -O2 -Wall -Wextra -fobjc-arc \
	    -framework Metal -framework Foundation -framework IOSurface -framework IOKit -framework CoreFoundation \
	    $< -o $@
	codesign --force --sign - $@

.PHONY: test-two-phase-producer
test-two-phase-producer: build/phx_two_phase_producer
	./build/phx_two_phase_producer --self-check

$(TEST_BIN_DIR)/test_rdna3_ip_dcn: src/amd/rdna3_ip_blocks.cpp src/amd/rdna3_dcn314_scanout.cpp src/amd/rdna3_rebar_uma.cpp tests/test_rdna3_ip_dcn.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

$(TEST_BIN_DIR)/test_build34_dcn_page_layout: tests/test_build34_dcn_page_layout.cpp tools/build34_dcn_page_layout.h \
        tools/build34_dcn_descriptor_backing.h tools/build34_dcn_render_lease.h tools/build34_dcn_render_binding.h \
        tools/build34_dcn_render_tlb.h tools/build34_dcn_physical_pages.h \
        tests/build34_dcn/IOKit/IOMemoryDescriptor.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -Itests/build34_dcn $< -o $@

$(TEST_BIN_DIR)/test_build34_dcn_flip_readback: tests/test_build34_dcn_flip_readback.cpp \
        tools/build34_dcn_firmware_home.h tools/build34_dcn_firmware_aperture.h tools/build34_dcn_flat_context.h \
        tools/build34_dcn_flip_program.h tools/build34_dcn_flip_geometry.h \
        tools/build34_dcn_flip_readback.h tools/build34_dcn_scanout_pin.h tools/build34_dcn_page_layout.h \
        tools/build34_dcn_render_lease.h tools/build34_dcn_descriptor_backing.h \
        tests/build34_dcn/IOKit/IOMemoryDescriptor.h src/amd/phx_dcn314_prog_regs.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -Itests/build34_dcn $< -o $@

$(TEST_BIN_DIR)/test_rdna3_ucode: src/amd/rdna3_ucode_extract.cpp tests/test_rdna3_ucode.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

$(TEST_BIN_DIR)/test_r3n_abi: src/uapi/r3n_user_client.cpp src/winsys/radv_r3n_winsys.cpp \
        src/uapi/phx_surf_share_client.cpp tests/test_r3n_abi.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -framework IOKit -framework CoreFoundation -o $@

# Selector 23 client state machine (offline; the RADV winsys + the plugin glue are the clients under test). It
# links the real client and winsys and the fake kernel in tests/fake_surf_share.h. No device is opened.
$(TEST_BIN_DIR)/test_surf_share_client: tests/test_surf_share_client.cpp tests/fake_surf_share.h \
        src/uapi/phx_surf_share_client.cpp src/uapi/phx_surf_share_client.h \
        src/winsys/radv_r3n_winsys.cpp src/winsys/radv_r3n_winsys.h src/uapi/r3n_user_client.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    tests/test_surf_share_client.cpp src/uapi/phx_surf_share_client.cpp src/uapi/r3n_user_client.cpp \
	    src/winsys/radv_r3n_winsys.cpp -framework IOKit -framework CoreFoundation -o $@

# The production Hello reply decode, including the live gate-on value 0xC0201 that the old low16 check rejected.
$(TEST_BIN_DIR)/test_surf_share_hello_decode: tests/test_surf_share_hello_decode.cpp \
        src/uapi/phx_surf_share_client.cpp src/uapi/phx_surf_share_client.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    tests/test_surf_share_hello_decode.cpp src/uapi/phx_surf_share_client.cpp \
	    -framework IOKit -framework CoreFoundation -o $@

# Production publish chain through the real C ABI (phx_surf_share_c.cpp) with a link-time fake transport.
$(TEST_BIN_DIR)/test_surf_share_publish: tests/test_surf_share_publish.cpp tests/fake_surf_share.h \
        src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_c.h \
        src/uapi/phx_surf_share_client.cpp src/uapi/phx_surf_share_client.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    tests/test_surf_share_publish.cpp src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_client.cpp \
	    -framework IOKit -framework CoreFoundation -o $@

$(TEST_BIN_DIR)/test_nvmtl_publish: tests/test_nvmtl_publish.cpp tests/fake_surf_share.h \
        src/nmplugin/nvmtl_surf_share.c src/nmplugin/nvmtl_surf_share.h \
        src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_c.h \
        src/uapi/phx_surf_share_client.cpp src/uapi/phx_surf_share_client.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -DNVMTL_SS_TEST -Wall -Wextra -O1 -Isrc -Isrc/uapi -c src/nmplugin/nvmtl_surf_share.c -o $(TEST_BIN_DIR)/nvmtl_surf_share_pub.o
	$(CXX) $(CXXFLAGS) -DNVMTL_SS_TEST -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    tests/test_nvmtl_publish.cpp $(TEST_BIN_DIR)/nvmtl_surf_share_pub.o src/uapi/phx_surf_share_c.cpp \
	    src/uapi/phx_surf_share_client.cpp -framework IOKit -framework CoreFoundation -o $@

$(TEST_BIN_DIR)/test_surf_share_renegotiate: tests/test_surf_share_renegotiate.cpp tests/fake_surf_share.h \
        src/nmplugin/nvmtl_surf_share.c src/nmplugin/nvmtl_surf_share.h \
        src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_c.h \
        src/uapi/phx_surf_share_client.cpp src/uapi/phx_surf_share_client.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -DNVMTL_SS_TEST -Wall -Wextra -O1 -Isrc -Isrc/uapi -c src/nmplugin/nvmtl_surf_share.c -o $(TEST_BIN_DIR)/nvmtl_surf_share_reneg.o
	$(CXX) $(CXXFLAGS) -DNVMTL_SS_TEST -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    tests/test_surf_share_renegotiate.cpp $(TEST_BIN_DIR)/nvmtl_surf_share_reneg.o src/uapi/phx_surf_share_c.cpp \
	    src/uapi/phx_surf_share_client.cpp -framework IOKit -framework CoreFoundation -o $@

$(TEST_BIN_DIR)/test_surf_share_two_phase: tests/test_surf_share_two_phase.cpp tests/fake_surf_share.h \
        src/nmplugin/nvmtl_surf_share.c src/nmplugin/nvmtl_surf_share.h \
        src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_c.h \
        src/uapi/phx_surf_share_client.cpp src/uapi/phx_surf_share_client.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -DNVMTL_SS_TEST -Wall -Wextra -O1 -Isrc -Isrc/uapi -c src/nmplugin/nvmtl_surf_share.c -o $(TEST_BIN_DIR)/nvmtl_surf_share_two_phase.o
	$(CXX) $(CXXFLAGS) -DNVMTL_SS_TEST -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    tests/test_surf_share_two_phase.cpp $(TEST_BIN_DIR)/nvmtl_surf_share_two_phase.o src/uapi/phx_surf_share_c.cpp \
	    src/uapi/phx_surf_share_client.cpp -framework IOKit -framework CoreFoundation -o $@

$(TEST_BIN_DIR)/test_phx_surf_provider: tests/test_phx_surf_provider.cpp tests/fake_surf_share.h \
        tests/test_phx_surf_provider_interpose.cpp \
        src/nmplugin/nvmtl_surf_share.c src/nmplugin/nvmtl_surf_share.h \
        src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_c.h \
        src/uapi/phx_surf_share_client.cpp src/uapi/phx_surf_share_client.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -O1 -Isrc -Isrc/uapi -c src/nmplugin/nvmtl_surf_share.c -o $(TEST_BIN_DIR)/nvmtl_surf_share_provider.o
	$(CXX) -std=c++17 -Wall -Wextra -Werror -O2 -DPHX_SS_REAL_ALIAS $(INCLUDES) -c src/uapi/phx_surf_share_c.cpp -o $(TEST_BIN_DIR)/phx_surf_share_c_real.o
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    tests/test_phx_surf_provider.cpp tests/test_phx_surf_provider_interpose.cpp \
	    $(TEST_BIN_DIR)/nvmtl_surf_share_provider.o \
	    $(TEST_BIN_DIR)/phx_surf_share_c_real.o \
	    src/uapi/phx_surf_share_client.cpp -framework IOKit -framework CoreFoundation -o $@

# Wave 11 (W11-NM1 / Item 235): selector-23 lifecycle under the real 64-entry kernel cap (>64 surface churn,
# unowned export cleanup, VRAM direct grant refcounting, close teardown, process & usage eligibility).
$(TEST_BIN_DIR)/test_surf_share_lifecycle: tests/test_surf_share_lifecycle.cpp tests/fake_surf_share.h \
        src/nmplugin/nvmtl_surf_share.c src/nmplugin/nvmtl_surf_share.h \
        src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_c.h \
        src/uapi/phx_surf_share_client.cpp src/uapi/phx_surf_share_client.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Isrc -Isrc/uapi -c src/nmplugin/nvmtl_surf_share.c -o $(TEST_BIN_DIR)/nvmtl_surf_share_lifecycle.o
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    tests/test_surf_share_lifecycle.cpp $(TEST_BIN_DIR)/nvmtl_surf_share_lifecycle.o \
	    src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_client.cpp \
	    -framework IOKit -framework CoreFoundation -o $@
$(TEST_BIN_DIR)/test_mesa_nominate: tests/test_mesa_nominate.cpp src/nmplugin/ac_darwin_nominate.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(TEST_BIN_DIR)/test_mesa_shared_noexec: tests/test_mesa_shared_noexec.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(TEST_BIN_DIR)/test_surf_export_span: tests/test_surf_export_span.cpp src/uapi/phx_surf_span.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(TEST_BIN_DIR)/test_nmplugin_video_decode_gate: tests/test_nmplugin_video_decode_gate.c src/nmplugin/nvmtl_video_decode_gate.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 $< -o $@

# CPU-only packed YCbCr 4:2:2 fixtures: colour bars, chroma order, frames and
# IOSurface offsets. Never creates a Vulkan or Metal device.
$(TEST_BIN_DIR)/test_nmplugin_packed_yuv422: tests/test_nmplugin_packed_yuv422.c src/nmplugin/nvmtl_packed_yuv422.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Isrc/nmplugin $< -o $@

$(TEST_BIN_DIR)/test_nmplugin_cache_integrity: tests/test_nmplugin_cache_integrity.c \
        src/nmplugin/nvmtl_cache_rec.h src/nmplugin/nvmtl_cache_version.h | $(TEST_BIN_DIR)
	$(CC) -std=gnu11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< -o $@

# Standalone Native Metal GFX11 ISA disk persistence cache & atomic prewarm engine (Item 183 / P7-1):
# deterministic SHA-256 keys, NMIS entries with header/payload CRC-32, atomic temp+rename writes,
# bounded LRU quota, and atomic prewarm index. CPU only, ASan + UBSan, mkdtemp-only disk tests.
$(TEST_BIN_DIR)/test_native_isa_cache: tests/test_native_isa_cache.c \
        src/nmplugin/nvmtl_native_isa_cache.h src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_file_safety.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_native_isa_cache.c -o $@

.PHONY: test-native-isa-cache
test-native-isa-cache: $(TEST_BIN_DIR)/test_native_isa_cache
	$(TEST_BIN_DIR)/test_native_isa_cache

$(TEST_BIN_DIR)/test_nmplugin_app_profile: tests/test_nmplugin_app_profile.c \
        src/nmplugin/nvmtl_app_profile.h | $(TEST_BIN_DIR)
	$(CC) -std=gnu11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< -o $@

# Stage 0 compute-backend routing + Stage 1 gfx1103 compute PM4 encoder. CPU only: the encoder writes into a
# caller-owned array and the mock transport records the bytes. No Vulkan, no Metal, no IOKit, no device, no GPU
# submit. The suite cross-checks every gfx11 register index and packet word against the repo's hardware-validated
# packets, so a drift fails offline. See docs/NATIVE-COMPUTE-BACKEND.md.
$(TEST_BIN_DIR)/test_native_compute_backend: tests/test_native_compute_backend.c \
        src/nmplugin/nvmtl_compute_backend.h src/nmplugin/nvmtl_pm4_compute.h \
        src/nmplugin/nvmtl_gfx1103_vecadd_u32.h src/nmplugin/nvmtl_gfx1103_reduce_u32.h \
        src/nmplugin/nvmtl_gfx1103_vecadd_spv.h src/nmplugin/nvmtl_app_profile.h \
        src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_wave_size.h \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_radv_binary.h src/nmplugin/nvmtl_radv_binary.c \
        src/nmplugin/nvmtl_native_compute.h src/nmplugin/nvmtl_native_compute.c \
        src/nmplugin/nvmtl_native_vmid.h src/nmplugin/nvmtl_native_abi.h \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_air_nir_abi.h src/nmplugin/nvmtl_air_nir_loader.h \
        src/nmplugin/nvmtl_air_nir_loader.c src/nmplugin/nvmtl_air_nvsc.h \
        src/nmplugin/nvmtl_air_nir_isa_cache.h src/nmplugin/nvmtl_air_nir_isa_cache.c \
        src/nmplugin/nvmtl_native_isa_cache.h src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_air_nir_gfx_layout.h src/nmplugin/nvmtl_air_nir_gfx_layout.c \
        src/nmplugin/nvmtl_air_nir_fc_encode.h src/nmplugin/nvmtl_air_nir_fc_encode.c \
        src/nmplugin/nvmtl_gfx11_spi_baryc.h src/nmplugin/nvmtl_file_safety.h \
        src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32.h \
        src/nmplugin/nvmtl_gfx1103_matmul_f32.h src/nmplugin/nvmtl_gfx1103_matmul_f32_spv.h \
        src/nmplugin/nvmtl_gfx1103_conv2d_f32.h src/nmplugin/nvmtl_gfx1103_conv2d_f32_spv.h \
        src/nmplugin/nvmtl_gfx1103_reduce_f32.h src/nmplugin/nvmtl_gfx1103_reduce_f32_spv.h Makefile | $(TEST_BIN_DIR)
	tmp="$@.tmp.$$$$"; \
	trap 'rm -rf "$$tmp" "$$tmp.dSYM"' EXIT HUP INT TERM; \
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_radv_binary.c src/nmplugin/nvmtl_native_compute.c \
	    src/nmplugin/nvmtl_native_runtime.c src/nmplugin/nvmtl_native_async.c \
	    src/nmplugin/nvmtl_air_nir_loader.c -o "$$tmp" && \
	mv -f "$$tmp" "$@" && rm -rf "$$tmp.dSYM" && trap - EXIT HUP INT TERM

# Stage 3 Phase 5 offline loader suite: strict opt-in selection, no-dlopen default invariant, missing-dylib /
# unsupported-request fail-closed refusals, and synthetic direct / overflow-argument-table / GFX11-scratch PM4
# encodings. CPU only, ASan + UBSan, no device.
$(TEST_BIN_DIR)/test_air_nir_loader: tests/test_air_nir_loader.c \
        src/nmplugin/nvmtl_air_nir_abi.h src/nmplugin/nvmtl_air_nir_loader.h \
        src/nmplugin/nvmtl_air_nvsc.h \
        src/nmplugin/nvmtl_air_nir_loader.c src/nmplugin/nvmtl_air_nir_isa_cache.h \
        src/nmplugin/nvmtl_air_nir_isa_cache.c src/nmplugin/nvmtl_native_isa_cache.h \
        src/nmplugin/nvmtl_native_isa_cache.c src/nmplugin/nvmtl_native_compute.h \
        src/nmplugin/nvmtl_native_compute.c src/nmplugin/nvmtl_pm4_compute.h \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_compute_backend.h \
        src/nmplugin/nvmtl_file_safety.h src/nmplugin/nvmtl_gfx11_spi_baryc.h \
        src/nmplugin/nvmtl_air_nir_gfx_layout.h src/nmplugin/nvmtl_air_nir_gfx_layout.c \
        src/nmplugin/nvmtl_air_nir_fc_encode.h src/nmplugin/nvmtl_air_nir_fc_encode.c \
        src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_wave_size.h Makefile | $(TEST_BIN_DIR)
	tmp="$@.tmp.$$$$"; \
	trap 'rm -rf "$$tmp" "$$tmp.dSYM"' EXIT HUP INT TERM; \
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_native_compute.c -o "$$tmp" && \
	mv -f "$$tmp" "$@" && rm -rf "$$tmp.dSYM" && trap - EXIT HUP INT TERM

# Stage 3 Phase 16 offline disk ISA cache glue suite: key identity, cold miss -> store -> warm hit byte-for-byte
# parity (compute VS/PS/FC distinct keys), corrupt/truncated/stale-ABI rejection, kill-switch, concurrent
# thread safety and size bounds. CPU only, ASan + UBSan, no device, no Mesa, no dylib.
$(TEST_BIN_DIR)/test_air_nir_isa_cache: tests/test_air_nir_isa_cache.c \
        src/nmplugin/nvmtl_air_nir_isa_cache.h src/nmplugin/nvmtl_air_nir_isa_cache.c \
        src/nmplugin/nvmtl_native_isa_cache.h src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_abi.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_air_nir_isa_cache.c src/nmplugin/nvmtl_native_isa_cache.c -o $@

.PHONY: test-air-nir-isa-cache
test-air-nir-isa-cache: $(TEST_BIN_DIR)/test_air_nir_isa_cache
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_air_nir_isa_cache
	@echo "test-air-nir-isa-cache: OK (Stage 3 Phase 16 disk ISA cache glue, 0 GPU submissions)"

# P0 zero-copy offline suite: coherence state machine, 16-CB zero-copy async, mixed RADV/native boundaries,
# deferred release, VMID A poison with zero-copy, and the default radv no-op path. CPU only, ASan + UBSan.
$(TEST_BIN_DIR)/test_native_compute_zerocopy: tests/test_native_compute_zerocopy.c \
        src/nmplugin/nvmtl_compute_backend.h src/nmplugin/nvmtl_pm4_compute.h \
        src/nmplugin/nvmtl_native_buf_coh.h src/nmplugin/nvmtl_native_vmid.h \
        src/nmplugin/nvmtl_native_abi.h src/nmplugin/nvmtl_native_runtime.h \
        src/nmplugin/nvmtl_native_compute.h \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32.h \
        src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_native_runtime.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_native_runtime.c src/nmplugin/nvmtl_native_async.c -o $@

# Native Compute P2 offline suite (Item 172 / P5-4): GFX11 dynamic threadgroup LDS (512B blocks),
# atomics coherency gate (CS_PARTIAL_FLUSH + ACQUIRE_MEM 0xC381), batched PKT3_DISPATCH_INDIRECT,
# opt-in/kill-switch gating, and telemetry counters. CPU only, ASan + UBSan.
$(TEST_BIN_DIR)/test_native_compute_p2: tests/test_native_compute_p2.c \
        src/nmplugin/nvmtl_compute_backend.h src/nmplugin/nvmtl_pm4_compute.h \
        src/nmplugin/nvmtl_native_compute.h src/nmplugin/nvmtl_native_compute.c \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_pm4_gfx11_tex.h \
        src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32.h \
        Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_native_compute.c \
	    src/nmplugin/nvmtl_native_runtime.c src/nmplugin/nvmtl_native_async.c \
	    src/nmplugin/nvmtl_air_nir_loader.c -o $@

.PHONY: test-native-compute-p2 test-metal-native-compute-p2-probe
# Native Compute P3 offline suite (Item 180 / P6-3): GFX11 2D & 2D-Array writable storage UAV SRDs,
# fail-closed UAV format/type/alignment/size refusals, post-UAV-store L1/L2 coherency, AIR -> NIR
# P2/P3 ABI bridge, and llama.cpp / MLX ML operator dispatch patterns. CPU only, ASan + UBSan.
$(TEST_BIN_DIR)/test_native_compute_p3: tests/test_native_compute_p3.c \
        src/nmplugin/nvmtl_compute_backend.h src/nmplugin/nvmtl_pm4_compute.h \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_native_buf_coh.h \
        src/nmplugin/nvmtl_native_compute.h src/nmplugin/nvmtl_native_compute.c \
        src/nmplugin/nvmtl_native_compute_p3.h src/nmplugin/nvmtl_native_compute_p3.c \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32.h \
        Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_native_compute.c \
	    src/nmplugin/nvmtl_native_runtime.c src/nmplugin/nvmtl_native_async.c \
	    src/nmplugin/nvmtl_air_nir_loader.c src/nmplugin/nvmtl_native_compute_p3.c -o $@

.PHONY: test-native-compute-p3 test-metal-native-compute-p3-probe
test-native-compute-p3: $(TEST_BIN_DIR)/test_native_compute_p3
	$(TEST_BIN_DIR)/test_native_compute_p3

# Native Metal Core Runtime Foundations (Item 184 / P7-2): GFX11 dynamic scratch allocator +
# TMPRING/scratch-base register programming, MTLHeap GPUVM sub-allocator with aliasing and
# EOP-fence deferred retirement, and cross-queue MTLEvent/MTLFence timeline sync + GFX11 PM4.
# Strictly offline CPU-only (ASan + UBSan). Zero live GPU submissions.
$(TEST_BIN_DIR)/test_native_scratch_heap_sync: tests/test_native_scratch_heap_sync.c \
        src/nmplugin/nvmtl_native_scratch.h src/nmplugin/nvmtl_native_scratch.c \
        src/nmplugin/nvmtl_native_heap.h src/nmplugin/nvmtl_native_heap.c \
        src/nmplugin/nvmtl_native_sync.h src/nmplugin/nvmtl_native_sync.c \
        Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_native_scratch.c \
	    src/nmplugin/nvmtl_native_heap.c src/nmplugin/nvmtl_native_sync.c -o $@

.PHONY: test-native-scratch-heap-sync
test-native-scratch-heap-sync: $(TEST_BIN_DIR)/test_native_scratch_heap_sync
	$(TEST_BIN_DIR)/test_native_scratch_heap_sync

test-metal-native-compute-p3-probe:
	python3 -B tests/test_metal_native_compute_p3_probe.py
	@echo "test-metal-native-compute-p3-probe: OK (offline Metal API P3 compute probe source/compile/offline tests, 0 GPU submissions)"

.PHONY: test-native-compute-metal-e2e
test-native-compute-metal-e2e:
	python3 -B tests/test_native_compute_metal_e2e.py
	@echo "test-native-compute-metal-e2e: OK (offline Metal compute E2E probe compile/offline/compat discovery tests, 0 GPU submissions)"

test-native-compute-p2: $(TEST_BIN_DIR)/test_native_compute_p2
	$(TEST_BIN_DIR)/test_native_compute_p2

test-metal-native-compute-p2-probe:
	python3 -B tests/test_metal_native_compute_p2_probe.py
	@echo "test-metal-native-compute-p2-probe: OK (offline Metal API P2 compute probe source/compile/offline tests, 0 GPU submissions)"

.PHONY: test-native-compute-backend
test-native-compute-backend: $(TEST_BIN_DIR)/test_native_compute_backend \
                             $(TEST_BIN_DIR)/test_native_compute_zerocopy \
                             $(TEST_BIN_DIR)/test_native_compute_p2 \
                             $(TEST_BIN_DIR)/test_native_compute_p3
	$(TEST_BIN_DIR)/test_native_compute_backend
	$(TEST_BIN_DIR)/test_native_compute_zerocopy
	$(TEST_BIN_DIR)/test_native_compute_p2
	$(TEST_BIN_DIR)/test_native_compute_p3

# Compile-only: the real transport adapter must type-check against src/uapi/r3n_user_client.h. It is never run by
# any test; every test uses the in-memory mock. A UAPI mismatch is a build failure here, not a hardware surprise.
.PHONY: check-native-compute-r3n
check-native-compute-r3n:
	$(CXX) -std=c++17 -Wall -Wextra -Werror $(INCLUDES) -Isrc/nmplugin -fsyntax-only \
	    -x c++ tests/native_compute_r3n_typecheck.cpp

# Compile-only: the Stage 2 native-compute translation units, with the same strictness the plugin build uses. No
# link, no bundle, no install, no live swap: -fsyntax-only compiles every function and every type and produces no
# object. This is how `make` proves nvmtl_pm4_compute.c, nvmtl_radv_binary.c, nvmtl_native_compute.c and
# nvmtl_native_runtime.c compile cleanly as part of the driver, without touching /System or /Library.
.PHONY: check-native-compute-compile
check-native-compute-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_pm4_compute.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_pm4_gfx11_tex.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_radv_binary.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_compute.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_compute_p3.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_runtime.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_async.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_pm4_phxn_c.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_air_nir_loader.c
	$(CC) -std=c11 -Wall -Wextra -Werror -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_air_nir_loader.c
	$(CC) -std=c11 -Wall -Wextra -Werror -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_air_nir_isa_cache.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_air_nir_gfx_layout.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_air_nir_fc_encode.c
	@echo "check-native-compute-compile: OK (13 translation units, no warnings, no link, no install)"

# Compile-only: the whole Metal plugin umbrella (NVMTLDevice.m #includes nvmtl_vk.c) with the Vulkan headers the
# real build uses. -fsyntax-only, so this never writes NVMTLDriver.new and never runs codesign: it proves the Stage 2
# wiring in nvmtl_vk.c compiles in the driver it belongs to, without a live bundle swap.
.PHONY: check-nmplugin-compile
check-nmplugin-compile:
	$(CC) -arch x86_64 -fobjc-arc -O0 -Wall -Wextra -Wno-protocol -Wno-incomplete-implementation \
	    -I$(VULKAN_HEADERS) -Isrc/nmplugin -fsyntax-only src/nmplugin/NVMTLDevice.m
	@echo "check-nmplugin-compile: OK (NVMTLDevice.m + nvmtl_vk.c, syntax only, no bundle written)"

# Stage 3 Phase 0: the AIR -> NIR -> ACO harness. Two halves, deliberately separate:
#
#   check-stage3-air-nir-poc   ALWAYS runs. It asserts the shape of the harness and that its resource-signature
#                              expectations still agree with the checked-in SPIR-V extraction
#                              (src/nmplugin/nvmtl_gfx1103_vecadd_u32.h). No Mesa, no compiler libraries, no link.
#
#   stage3-air-nir-poc         Runs only when MESA_DIR and MESA_BUILD are set. It builds and runs the real harness
#                              against an external Mesa tree. Mesa lives outside the repository by design: libnir and
#                              libaco are `build_by_default : false` internal targets with no install rule, so a
#                              checkout plus a build is a prerequisite, not a dependency this Makefile can assume.
#
# Neither half opens a device, a Vulkan instance, a BO or a queue, and neither touches the live bundle, the trust
# list, the AuxKC, EFI or NVRAM. See docs/STAGE3-AIR-NIR-POC.md.
STAGE3_POC_DIR = tools/stage3_air_nir_poc
STAGE3_POC_BIN = $(STAGE3_POC_DIR)/air_nir_poc

.PHONY: check-stage3-air-nir-poc
check-stage3-air-nir-poc:
	python3 -B tests/test_stage3_air_nir_poc.py
	@echo "check-stage3-air-nir-poc: OK (harness shape + SPIR-V resource-signature agreement, no Mesa needed)"

# Stage 3 Phase 1: the AIR -> NIR -> ACO front end, the narrow C ABI, and the three real AIR kernels. Same two
# halves as Phase 0:
#
#   check-stage3-air-nir-phase1  ALWAYS runs. It asserts the fixtures still carry the AIR metadata the front end
#                                reads, that the narrow ABI keeps the §7.5 shape, that the zero-diagnostics gate
#                                and condition 1 are still implemented, and that no source file names a device or a
#                                live system path. No Mesa, no compiler libraries, no link.
#
#   stage3-air-nir-phase1        Runs only when MESA_DIR and MESA_BUILD are set. It builds and runs the real
#                                harness for all three kernels at both workgroup shapes, then the G4 timing runs.
#
# Neither half opens a device, a Vulkan instance, a BO or a queue, and neither touches the live bundle, the trust
# list, the AuxKC, EFI or NVRAM. See docs/STAGE3-AIR-NIR-PHASE1.md.
STAGE3_P1_BIN = $(STAGE3_POC_DIR)/air_nir_phase1

.PHONY: check-stage3-air-nir-phase1
check-stage3-air-nir-phase1:
	python3 -B tests/test_stage3_phase1.py
	@echo "check-stage3-air-nir-phase1: OK (fixtures + ABI shape + gate presence, no Mesa needed)"

.PHONY: stage3-air-nir-phase1
stage3-air-nir-phase1:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase1: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) sh $(STAGE3_POC_DIR)/build.sh && \
	    nice -n 15 $(STAGE3_P1_BIN) --all && \
	    nice -n 15 $(STAGE3_P1_BIN) --fixture=tests/fixtures/stage3_air/vecadd.ll --tg=64,1,1 --repeat=50 --quiet && \
	    nice -n 15 $(STAGE3_P1_BIN) --fixture=tests/fixtures/stage3_air/simdgroup_reduce.ll --tg=64,1,1 --repeat=50 --quiet && \
	    nice -n 15 $(STAGE3_P1_BIN) --fixture=tests/fixtures/stage3_air/simdgroup_reduce.ll --tg=48,1,1 --repeat=50 --quiet && \
	    nice -n 15 $(STAGE3_P1_BIN) --fixture=tests/fixtures/stage3_air/ptr_phi_store.ll --tg=64,1,1 --repeat=50 --quiet && \
	    echo "stage3-air-nir-phase1: OK (G1/G2 for 4 shapes + G4 medians)"; \
	fi

# Stage 3 Phase 2: the real AIR cache coverage scan and the same-process SPIR-V -> NIR -> ACO baseline. Same two
# halves as Phase 0 and Phase 1:
#
#   check-stage3-air-nir-phase2  ALWAYS runs. It asserts the scanner's CLI and crash isolation, the SPIR-V bench's
#                                G1/G2 gates and its timing discipline, the GLSL twins, the privacy rule that keeps
#                                Apple IR out of the repository, and the three Phase 1 correctness bugs Phase 2
#                                fixed. No Mesa, no compiler libraries, no link.
#
#   stage3-air-nir-phase2        Runs only when MESA_DIR and MESA_BUILD are set. It builds the scanner and the
#                                SPIR-V bench, scans a synthetic fixture directory, and runs the 50-round G3/G4
#                                comparison. The real 12,372-module cache scan is deliberately NOT in this target:
#                                it reads a machine-specific path and takes about 45 seconds, so it is a documented
#                                command in docs/STAGE3-AIR-NIR-PHASE2.md §9 rather than a build step.
#
# Neither half opens a device, a Vulkan instance, a BO or a queue, and neither touches the live bundle, the trust
# list, the AuxKC, EFI or NVRAM. See docs/STAGE3-AIR-NIR-PHASE2.md.
STAGE3_P2_SCAN = $(STAGE3_POC_DIR)/air_nir_scan
STAGE3_P2_BENCH = $(STAGE3_POC_DIR)/air_nir_spv_bench

.PHONY: check-stage3-air-nir-phase2
check-stage3-air-nir-phase2:
	python3 -B tests/test_stage3_phase2.py
	@echo "check-stage3-air-nir-phase2: OK (scanner CLI + crash isolation, G1/G2 gates, privacy rule, no Mesa needed)"

.PHONY: stage3-air-nir-phase2
stage3-air-nir-phase2:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase2: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) sh $(STAGE3_POC_DIR)/build.sh && \
	    echo "stage3-air-nir-phase2: scanning tests/fixtures/stage3_air as a synthetic corpus" && \
	    nice -n 15 $(STAGE3_P2_SCAN) --dir=tests/fixtures/stage3_air --top=10 && \
	    nice -n 15 $(STAGE3_P2_BENCH) --repeat=50 && \
	    echo "stage3-air-nir-phase2: OK (synthetic scan + G3/G4 same-process comparison, 50 rounds)"; \
	fi

.PHONY: stage3-air-nir-poc
stage3-air-nir-poc:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-poc: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) sh $(STAGE3_POC_DIR)/build.sh && \
	    nice -n 15 $(STAGE3_POC_BIN) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) sh $(STAGE3_POC_DIR)/pass-matrix.sh; \
	fi

# Stage 3 Phase 3: the front-end widening that clears the crash classes and the generic constructs the Phase 2
# After histogram ranked. Same two halves as every phase before it:
#
#   check-stage3-air-nir-phase3  ALWAYS runs. It asserts the new synthetic fixtures exist and are MIT, that the
#                                front end gained `switch`, `shufflevector`, the `air.convert.*` and pure-math
#                                intrinsic tables, forward-referenced named structs, wide vector fields,
#                                pointer-valued selects, LLVM hex float literals and threadgroup buffer arguments,
#                                that the compiler chain's new passes are at the positions that make ACO accept
#                                their output, that the Phase 3 dangling-options bug stays fixed, that the crash
#                                classification can print nothing but a Mesa source basename and a lowercase
#                                expression, and that no Apple IR entered the repository. No Mesa needed.
#
#   stage3-air-nir-phase3        Runs only when MESA_DIR and MESA_BUILD are set. It builds the harness and runs
#                                every fixture -- the four Phase 1 shapes and the five Phase 3 ones -- through G1
#                                and G2, then scans the fixture directory as a synthetic corpus. The real 12,372
#                                module cache scan is deliberately NOT here: it reads a machine-specific path and
#                                takes about a minute, so it is a documented command in
#                                docs/STAGE3-AIR-NIR-PHASE3.md §9 rather than a build step.
#
# Neither half opens a device, a Vulkan instance, a BO or a queue, and neither touches the live bundle, the trust
# list, the AuxKC, EFI or NVRAM. See docs/STAGE3-AIR-NIR-PHASE3.md.
STAGE3_P3_FIXTURES = switch_select shufflevector_shapes air_math_family threadgroup_buffer parser_shapes

.PHONY: check-stage3-air-nir-phase3
check-stage3-air-nir-phase3:
	python3 -B tests/test_stage3_phase3.py
	@echo "check-stage3-air-nir-phase3: OK (new fixtures + widening contracts + crash-site filter + privacy, no Mesa needed)"

.PHONY: stage3-air-nir-phase3
stage3-air-nir-phase3:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase3: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) sh $(STAGE3_POC_DIR)/build.sh && \
	    nice -n 15 $(STAGE3_P1_BIN) --all && \
	    for fx in $(STAGE3_P3_FIXTURES); do \
	        nice -n 15 $(STAGE3_P1_BIN) --fixture=tests/fixtures/stage3_air/$$fx.ll --tg=64,1,1 --quiet || exit 1; \
	    done && \
	    echo "stage3-air-nir-phase3: scanning tests/fixtures/stage3_air as a synthetic corpus" && \
	    nice -n 15 $(STAGE3_P2_SCAN) --dir=tests/fixtures/stage3_air --top=10 --crash-sites && \
	    echo "stage3-air-nir-phase3: OK (G1/G2 for 4 Phase 1 + 5 Phase 3 shapes, synthetic scan)"; \
	fi


# Stage 3 Phase 4A: the first real-hardware run of the AIR -> NIR -> ACO front end on the 780M. The probe lives
# outside tools/stage3_air_nir_poc because it links IOKit for its --live half; the host-only boundary of that
# directory is unchanged.
#
#   check-stage3-air-nir-phase4a       ALWAYS runs. Source/contract tests for the GFX11 scratch encoding, the
#                                      probe's dry/live split and the privacy rules; with MESA_DIR/MESA_BUILD set it
#                                      also builds the probe and runs --dry-run (still zero device opens).
#
#   stage3-air-nir-phase4a-dry-run     Runs only when MESA_DIR and MESA_BUILD are set. It compiles all 10 cases,
#                                      runs G1/G2, encodes the PM4 IBs and walks them with the CP gate. It NEVER
#                                      passes --live: a live submit needs explicit owner approval and the hardware
#                                      safety gate, so --live is a documented manual command in
#                                      docs/STAGE3-AIR-NIR-PHASE4A.md.
STAGE3_P4_PROBE = build/tools/air_nir_live_probe
STAGE3_P4_DIR = tools/stage3_live_probe

$(STAGE3_P4_PROBE): $(STAGE3_P4_DIR)/air_nir_live_probe.c $(STAGE3_P4_DIR)/build.sh \
        $(STAGE3_POC_DIR)/air_nir_abi.h $(STAGE3_POC_DIR)/air_nir_internal.h \
        $(STAGE3_POC_DIR)/air_nir_frontend.c $(STAGE3_POC_DIR)/air_nir_compiler.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_pm4_phxn_c.h src/nmplugin/nvmtl_pm4_phxn_c.c Makefile
	@if [ -z "$(MESA_DIR)" ]; then \
	    echo "$(STAGE3_P4_PROBE): set MESA_DIR (see docs/STAGE3-AIR-NIR-POC.md §2)." >&2; \
	    exit 2; \
	fi
	MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) sh $(STAGE3_P4_DIR)/build.sh $@

.PHONY: check-stage3-air-nir-phase4a
check-stage3-air-nir-phase4a:
	python3 -B tests/test_stage3_phase4a.py
	@echo "check-stage3-air-nir-phase4a: OK (GFX11 scratch contract + probe dry/live split + privacy, no Mesa needed)"

.PHONY: stage3-air-nir-phase4a-dry-run
stage3-air-nir-phase4a-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase4a-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) sh $(STAGE3_P4_DIR)/build.sh $(STAGE3_P4_PROBE) && \
	    nice -n 15 $(STAGE3_P4_PROBE) --dry-run; \
	fi

# Stage 3 Phase 4B: module-internal helper inlining, the >16-word overflow argument-table ABI, and the mechanical
# front-end widenings, verified on the 780M for 12 cases (Phase 4A's 10 plus helper_inline_basic and wide_arg_buffer).
#
#   check-stage3-air-nir-phase4b       ALWAYS runs. Contract tests for the inliner, the argument-table ABI, the
#                                      mechanical widenings, the 12-case probe and privacy; with MESA_DIR/MESA_BUILD
#                                      set it also builds the probe and runs --dry-run (zero device opens).
#
#   stage3-air-nir-phase4b-dry-run     Runs only when MESA_DIR and MESA_BUILD are set. It compiles all 12 cases,
#                                      runs G1/G2, lays out the argument table and walks the PM4 IBs with the CP
#                                      gate. It NEVER passes --live: a live submit needs explicit owner approval and
#                                      the hardware safety gate, so --live is a documented manual command in
#                                      docs/STAGE3-AIR-NIR-PHASE4B.md.
.PHONY: check-stage3-air-nir-phase4b
check-stage3-air-nir-phase4b:
	python3 -B tests/test_stage3_phase4b.py
	@echo "check-stage3-air-nir-phase4b: OK (inliner + argument-table ABI + widening contracts + privacy, no Mesa needed)"

.PHONY: stage3-air-nir-phase4b-dry-run
stage3-air-nir-phase4b-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase4b-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) sh $(STAGE3_P4_DIR)/build.sh $(STAGE3_P4_PROBE) && \
	    nice -n 15 $(STAGE3_P4_PROBE) --dry-run; \
	fi

# Stage 3 Phase 5: the standalone versioned-C-ABI compiler dylib (libnullarc_air_nir.dylib) and the strict opt-in
# dlopen loader + AIR PM4 layout helpers in the native compute backend.
#
#   check-stage3-air-nir-phase5       ALWAYS runs. Source/contract tests for the versioned ABI, the loader's strict
#                                     opt-in selection and fail-closed fallback matrix, the PM4 layout helpers, the
#                                     nm -gU / otool -L boundary, the Makefile targets and the RAW privacy audit;
#                                     it also builds and runs the C loader unit test without Mesa.
#
#   stage3-air-nir-dylib              Builds tools/stage3_air_nir_poc/libnullarc_air_nir.dylib against MESA_DIR and
#                                     MESA_BUILD. Skips cleanly (exit 0) when either is unset.
#
#   stage3-air-nir-phase5-dry-run     Builds the dylib and runs the real end-to-end fixture compilation through
#                                     dlopen into validated PM4 IBs. Host-only: no device, no live submit, no live
#                                     system file is touched. Skips cleanly (exit 0) when MESA_DIR/MESA_BUILD are unset.
STAGE3_P5_DYLIB = $(STAGE3_POC_DIR)/libnullarc_air_nir.dylib

.PHONY: check-stage3-air-nir-phase5
check-stage3-air-nir-phase5: $(TEST_BIN_DIR)/test_air_nir_loader
	$(TEST_BIN_DIR)/test_air_nir_loader
	python3 -B tests/test_stage3_phase5.py
	@echo "check-stage3-air-nir-phase5: OK (ABI + loader + PM4 helpers + privacy, no Mesa needed)"

.PHONY: stage3-air-nir-dylib
stage3-air-nir-dylib:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-dylib: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB); \
	fi

.PHONY: stage3-air-nir-phase5-dry-run
stage3-air-nir-phase5-dry-run: $(TEST_BIN_DIR)/test_air_nir_loader
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase5-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    nice -n 15 $(TEST_BIN_DIR)/test_air_nir_loader && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase5.py; \
	fi

.PHONY: stage3-air-nir-phase5
stage3-air-nir-phase5: $(TEST_BIN_DIR)/test_air_nir_loader
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase5: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    nice -n 15 $(TEST_BIN_DIR)/test_air_nir_loader && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase5.py; \
	fi

# Stage 3 Phase 6: dependency-ordered AIR block emission (the matmul_128_f32 `%add32` fallback), the high-leverage
# pure-buffer widenings, and the four end-to-end MSL kernel shapes compiled through the dylib into GFX11 Wave32 ISA
# + validated PM4 IBs.
#
#   check-stage3-air-nir-phase6       ALWAYS runs. Source/contract tests for dependency-ordered block emission, the
#                                     matmul and E2E fixtures, the new widenings, the Makefile targets and the RAW
#                                     privacy audit; with MESA_DIR/MESA_BUILD set it also builds the dylib, runs
#                                     nm -gU / otool -L, and compiles the four fixtures into validated PM4 IBs.
#
#   stage3-air-nir-phase6-dry-run     Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib and runs
#                                     the host-only fixture compile + PM4 IB validation. It NEVER passes --live and
#                                     skips cleanly (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase6
check-stage3-air-nir-phase6: $(TEST_BIN_DIR)/test_air_nir_loader
	$(TEST_BIN_DIR)/test_air_nir_loader
	python3 -B tests/test_stage3_phase6.py
	@echo "check-stage3-air-nir-phase6: OK (matmul fix + E2E fixtures + coverage widenings + privacy, no Mesa needed)"

.PHONY: stage3-air-nir-phase6-dry-run
stage3-air-nir-phase6-dry-run: $(TEST_BIN_DIR)/test_air_nir_loader
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase6-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase6.py; \
	fi

# Stage 3 Phase 7: pure-buffer coverage push (>= 50% release: constant globals, global/local atomics, cospi/sinpi/tanpi,
# quad subgroup ops, parser/CFG robustness) and opt-in 2D texture/sampler AIR frontend lowering (fail-closed by default).
#
#   check-stage3-air-nir-phase7       ALWAYS runs. Source/contract tests for Phase 7 widenings, the five new MIT
#                                     fixtures, fail-closed default texture contract, Makefile targets, and strict RAW
#                                     privacy audit; with MESA_DIR/MESA_BUILD set it also builds the dylib, checks
#                                     nm -gU / otool -L, and compiles all Phase 6 + Phase 7 fixtures through G1/G2.
#
#   stage3-air-nir-phase7-dry-run     Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib and runs
#                                     the host-only Phase 7 integration suite. NEVER passes --live; skips cleanly
#                                     (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase7
check-stage3-air-nir-phase7: $(TEST_BIN_DIR)/test_air_nir_loader
	$(TEST_BIN_DIR)/test_air_nir_loader
	python3 -B tests/test_stage3_phase7.py
	@echo "check-stage3-air-nir-phase7: OK (pure-buffer coverage push + 2D texture frontend + privacy, no Mesa needed)"

.PHONY: stage3-air-nir-phase7-dry-run
stage3-air-nir-phase7-dry-run: $(TEST_BIN_DIR)/test_air_nir_loader
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase7-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase7.py; \
	fi

# Stage 3 Phase 8: zero-crash ACO hardening, > 70% pure-buffer coverage (BF16, pack/unpack, simd/quad, coherent I/O)
# and bounded opt-in 2D texture widening (fail-closed by default).
#
#   check-stage3-air-nir-phase8       ALWAYS runs. Source/contract tests for Phase 8 ACO hardening and front-end
#                                     widenings, the two new MIT fixtures, fail-closed default texture contract,
#                                     Makefile targets, and strict RAW privacy audit; with MESA_DIR/MESA_BUILD set
#                                     it also builds the dylib, checks nm -gU / otool -L, and compiles all Phase 6,
#                                     Phase 7, and Phase 8 fixtures through G1/G2 Wave32.
#
#   test-stage3-phase8                Alias for check-stage3-air-nir-phase8.
#
#   stage3-air-nir-phase8-dry-run     Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib and runs
#                                     the host-only Phase 8 integration suite. NEVER passes --live; skips cleanly
#                                     (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase8 test-stage3-phase8
check-stage3-air-nir-phase8: $(TEST_BIN_DIR)/test_air_nir_loader
	$(TEST_BIN_DIR)/test_air_nir_loader
	python3 -B tests/test_stage3_phase8.py
	@echo "check-stage3-air-nir-phase8: OK (zero-crash ACO hardening + Phase 8 fixtures + privacy, no Mesa needed)"

test-stage3-phase8: check-stage3-air-nir-phase8

.PHONY: stage3-air-nir-phase8-dry-run
stage3-air-nir-phase8-dry-run: $(TEST_BIN_DIR)/test_air_nir_loader
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase8-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase8.py; \
	fi

# Stage 3 Phase 9: opt-in AIR -> NIR -> ACO Vertex (!air.vertex -> GFX11 NGG-VS) & Fragment (!air.fragment -> GFX11 PS)
# graphics shader compiler extension, 4 MIT synthetic G1 WindowServer fixtures, and 3D Pipeline/SPIR-V cache audit.
#
#   check-stage3-air-nir-phase9       ALWAYS runs. Source/contract tests for VS/PS opt-in lowering & GFX11 register
#                                     metadata, 4 MIT graphics fixtures, fail-closed compute separation, Makefile
#                                     targets, and RAW privacy audit; with MESA_DIR/MESA_BUILD set it also builds
#                                     libnullarc_air_nir.dylib + air_nir_phase1, verifies nm -gU / otool -L, and
#                                     compiles all 4 VS/PS fixtures through G1/G2 Wave32 with zero ACO diagnostics.
#
#   test-stage3-phase9                Alias for check-stage3-air-nir-phase9.
#
#   stage3-air-nir-phase9-dry-run     Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib + harness
#                                     and runs the host-only Phase 9 graphics suite. NEVER passes --live; skips
#                                     cleanly (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase9 test-stage3-phase9
check-stage3-air-nir-phase9:
	python3 -B tests/test_stage3_phase9_graphics.py
	@echo "check-stage3-air-nir-phase9: OK (VS/PS graphics extension + 4 MIT fixtures + privacy, no Mesa needed)"

test-stage3-phase9: check-stage3-air-nir-phase9

.PHONY: stage3-air-nir-phase9-dry-run
stage3-air-nir-phase9-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase9-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase9_graphics.py; \
	fi

# Stage 3 3D Graphics Extension (Item 161): minimal MRT0+MRT1 fragment outputs (FRAG_RESULT_DATA0/1,
# SPI_SHADER_COL_FORMAT=0x44, CB_SHADER_MASK=0xFF for MRT2 only; single-RT shaders stay byte-identical)
# and 3 MIT 3D fixtures (gfx_vs_3d_vbo_color, gfx_ps_3d_vertex_color, gfx_ps_3d_mrt2_color).
#
#   check-stage3-3d-graphics         ALWAYS runs. Source/contract tests for the 3D fixtures, MRT2
#                                    extension (ps_num_mrt), G2 probe Makefile wiring, and RAW privacy
#                                    audit; with MESA_DIR/MESA_BUILD set it also builds the dylib + harness
#                                    and verifies all 7 graphics fixtures (0 ACO diagnostics, exact
#                                    metadata, pinned dual-tree canonical hashes).
#
#   test-stage3-3d-graphics          Alias for check-stage3-3d-graphics.
#
#   stage3-3d-graphics-dry-run       Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib
#                                    and runs the 3D fixture suite. NEVER passes --live; skips cleanly
#                                    (exit 0) when either variable is unset.
.PHONY: check-stage3-3d-graphics test-stage3-3d-graphics
check-stage3-3d-graphics:
	python3 -B tests/test_stage3_3d_fixtures.py
	@echo "check-stage3-3d-graphics: OK (3D MRT extension + 3 MIT fixtures + privacy, no Mesa needed)"

test-stage3-3d-graphics: check-stage3-3d-graphics

.PHONY: stage3-3d-graphics-dry-run
stage3-3d-graphics-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-3d-graphics-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_3d_fixtures.py; \
	fi

# Stage 3 Phase 11: 2D texture coverage push (85%+) and graphics VS/PS corpus expansion.
#
#   check-stage3-air-nir-phase11     ALWAYS runs. Source/contract tests for 2D-array + depth2d lowerings, fail-closed
#                                    forbidden kinds and runtime texture2d_array rejection, 3 MIT fixtures, Makefile
#                                    targets, and RAW privacy audit; with MESA_DIR/MESA_BUILD set it also builds
#                                    libnullarc_air_nir.dylib + air_nir_phase1, verifies nm -gU / otool -L, and
#                                    compiles the G2/G4 fixtures with exact loader/phase1 ISA parity.
#
#   test-stage3-phase11              Alias for check-stage3-air-nir-phase11.
#
#   stage3-air-nir-phase11-dry-run   Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib + harness
#                                    and runs the host-only Phase 11 suite. NEVER passes --live; skips cleanly
#                                    (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase11 test-stage3-phase11
check-stage3-air-nir-phase11:
	python3 -B tests/test_stage3_phase11_tex85_gfx.py
	@echo "check-stage3-air-nir-phase11: OK (2D-array/depth2d + graphics fixtures + privacy, no Mesa needed)"

test-stage3-phase11: check-stage3-air-nir-phase11

.PHONY: stage3-air-nir-phase11-dry-run
stage3-air-nir-phase11-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase11-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase11_tex85_gfx.py; \
	fi

# Stage 3 Phase 12: graphics VS/PS coverage sprint + texture2d_array runtime opt-in wiring.
#
#   check-stage3-air-nir-phase12     ALWAYS runs. Source/contract tests for VS stage_in, MRT0..7, depth/sample_mask,
#                                    32-entry PS input cntl, rgb565/grad lowerings, fail-closed forbidden kinds,
#                                    the conditional texture2d_array runtime opt-in gate, GFX11 2D-array T# builder,
#                                    async array slots, 7 MIT fixtures, Makefile targets, C unit suites, and RAW
#                                    privacy audit; with MESA_DIR/MESA_BUILD set it also builds libnullarc_air_nir.dylib
#                                    + air_nir_phase1, verifies nm -gU / otool -L, and compiles the G2/G4 fixtures with
#                                    exact loader/phase1 ISA parity.
#
#   test-stage3-phase12              Alias for check-stage3-air-nir-phase12.
#
#   stage3-air-nir-phase12-dry-run   Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib + harness
#                                    and runs the host-only Phase 12 suite. NEVER passes --live; skips cleanly
#                                    (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase12 test-stage3-phase12
check-stage3-air-nir-phase12:
	python3 -B tests/test_stage3_phase12_gfx_tex2darray.py
	@echo "check-stage3-air-nir-phase12: OK (graphics VS/PS + texture2d_array opt-in + privacy, no Mesa needed)"

test-stage3-phase12: check-stage3-air-nir-phase12

.PHONY: stage3-air-nir-phase12-dry-run
stage3-air-nir-phase12-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase12-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase12_gfx_tex2darray.py; \
	fi

# Stage 3 Phase 13: texture3d/texturecube frontend lowering, residual graphics fixes & fail-closed guards.
#
#   check-stage3-air-nir-phase13     ALWAYS runs. Source/contract tests for 3D/cube metadata and intrinsic
#                                    lowering, array_ref<texture...> offline coverage, cube coord lowering,
#                                    compute non-compare 8-bit ALU lowering, 5 MIT fixtures, runtime fail-closed
#                                    guards, C unit suites, Makefile targets and RAW privacy audit; with
#                                    MESA_DIR/MESA_BUILD set it also builds the dylib + harness, verifies
#                                    nm/otool ABI, and checks direct-dylib/phase1 ISA parity plus loader gates.
#
#   test-stage3-phase13              Alias for check-stage3-air-nir-phase13.
#
#   stage3-air-nir-phase13-dry-run   Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib + harness
#                                    and runs the host-only Phase 13 suite. NEVER passes --live; skips cleanly
#                                    (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase13 test-stage3-phase13
check-stage3-air-nir-phase13:
	python3 -B tests/test_stage3_phase13_tex3d_cube.py
	python3 -B tests/test_stage3_phase14_funcconst_bindless.py
	@echo "check-stage3-air-nir-phase13: OK (texture3d/texturecube + residual fixes + fail-closed guards, no Mesa needed)"

test-stage3-phase13: check-stage3-air-nir-phase13

.PHONY: stage3-air-nir-phase13-dry-run
stage3-air-nir-phase13-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase13-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase13_tex3d_cube.py; \
	fi

# Stage 3 Phase 14: Function Constants specialization, Argument Buffer / bindless frontend lowering & 85%+ graphics
# coverage sprint.
#
#   check-stage3-air-nir-phase14     ALWAYS runs. Source/contract tests for function-constant metadata parsing
#                                    and NULLARC_AIR_FC_SPEC folding, argument-buffer descriptor recognition and
#                                    metadata summaries, clip_distance / layer / viewport VS outputs, unused
#                                    texture args, runtime pre-dlopen fail-closed guards, C unit suites, MIT
#                                    fixtures, Makefile targets and RAW privacy audit. With MESA_DIR/MESA_BUILD
#                                    set it also builds the dylib + harness, checks nm/otool ABI, and verifies
#                                    direct-dylib/phase1 ISA parity and runtime loader gates.
#
#   test-stage3-phase14              Alias for check-stage3-air-nir-phase14.
#
#   stage3-air-nir-phase14-dry-run   Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib + harness
#                                    and runs the host-only Phase 14 suite. NEVER passes --live; skips cleanly
#                                    (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase14 test-stage3-phase14
check-stage3-air-nir-phase14:
	python3 -B tests/test_stage3_phase14_funcconst_bindless.py
	@echo "check-stage3-air-nir-phase14: OK (function constants + argument buffer/bindless + graphics coverage + fail-closed guards, no Mesa needed)"

test-stage3-phase14: check-stage3-air-nir-phase14

.PHONY: stage3-air-nir-phase14-dry-run
stage3-air-nir-phase14-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase14-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase14_funcconst_bindless.py; \
	fi

# Stage 3 Phase 15 (Wave 7A / P11-1): Controlled opt-in loader unblocking for Function Constants,
# Argument Buffers / Bindless, and texture3d/texturecube, Metal API FC marshaling across the
# 6-export / 3-dep dylib ABI, and docs/roadmap.md refresh.
#
#   check-stage3-air-nir-phase15     ALWAYS runs (no Mesa needed). Verifies Phase 15 ABI/loader/Metal wiring,
#                                    ASan/UBSan test_air_nir_loader, dry-run skip, and refreshed docs/roadmap.md.
#   test-stage3-phase15              Alias for check-stage3-air-nir-phase15.
#   stage3-air-nir-phase15-dry-run   Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib + harness
#                                    and runs the full host-only Phase 15 round-trip suite. NEVER passes --live;
#                                    skips cleanly (exit 0) when either variable is unset.
.PHONY: check-stage3-air-nir-phase15 test-stage3-phase15
check-stage3-air-nir-phase15:
	python3 -B tests/test_stage3_phase15_loader_unblock.py
	@echo "check-stage3-air-nir-phase15: OK (Phase 15 opt-in loader unblocking + Metal FC wiring + roadmap refresh, no Mesa needed)"

test-stage3-phase15: check-stage3-air-nir-phase15

.PHONY: stage3-air-nir-phase15-dry-run
stage3-air-nir-phase15-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase15-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase15_loader_unblock.py; \
	fi

# Stage 3 Phase 16 (Wave 7C / P11-2): graphics parity (MRT1-only + air.discard_fragment lowering, visible-function
# table/reference fail-closed classification) and the atomic disk ISA cache warm-start.
#
#   check-stage3-air-nir-phase16     ALWAYS runs (no Mesa needed). Source/contract + ASan/UBSan C unit suites,
#                                    Makefile/CI wiring and privacy checks.
#   test-stage3-phase16              Alias for check-stage3-air-nir-phase16.
#   stage3-air-nir-phase16-dry-run   Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib + harness and
#                                    runs the full host-only Phase 16 suite (no --live; skips cleanly otherwise).
.PHONY: check-stage3-air-nir-phase16 test-stage3-phase16
check-stage3-air-nir-phase16:
	python3 -B tests/test_stage3_phase16_graphics_cache.py
	python3 -B tests/test_stage3_phase18_graphics.py
	python3 -B tests/test_wave16_nm2_g2_contract.py
	python3 -B tests/test_wave16_nm3_telemetry.py
	python3 -B tests/test_wave16_nm3_coherency.py
	python3 -B tests/test_wave16_nm3_mixed_cb.py
	python3 -B tests/test_wave16_nm3_probes.py
	@echo "check-stage3-air-nir-phase16: OK (MRT1+discard, visible-fn fail-closed, disk ISA cache warm-start, no Mesa needed)"

test-stage3-phase16: check-stage3-air-nir-phase16

.PHONY: stage3-air-nir-phase16-dry-run
stage3-air-nir-phase16-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase16-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase16_graphics_cache.py; \
	fi

# Stage 3 Phase 17 (Wave 8A / W8-C1): post-tessellation vertex shader (!"air.patch") lowering with explicit
# air.patch_id / air.position_in_patch USER_DATA arguments (runtime loader still keeps air.patch fail-closed), and
# the W8-C1b native Set-0 inline push-constant mask reconciliation that fixes p3_quant_matmul_gemv (tg 32x2x1).
#
#   check-stage3-air-nir-phase17     ALWAYS runs (no Mesa needed). Source/contract + ASan/UBSan C unit suites,
#                                    Makefile/CI wiring and privacy checks.
#   test-stage3-phase17              Alias for check-stage3-air-nir-phase17.
#   stage3-air-nir-phase17-dry-run   Runs only when MESA_DIR and MESA_BUILD are set. Builds the dylib + harness and
#                                    runs the full host-only Phase 17 suite (no --live; skips cleanly otherwise).
.PHONY: check-stage3-air-nir-phase17 test-stage3-phase17
check-stage3-air-nir-phase17:
	python3 -B tests/test_stage3_phase17_graphics.py
	@echo "check-stage3-air-nir-phase17: OK (air.patch VS lowering + W8-C1b inline PC mask, no Mesa needed)"

test-stage3-phase17: check-stage3-air-nir-phase17

.PHONY: stage3-air-nir-phase17-dry-run
stage3-air-nir-phase17-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase17-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 sh $(STAGE3_POC_DIR)/build_dylib.sh $(STAGE3_P5_DYLIB) && \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase17_graphics.py; \
	fi

# Stage 3 Phase 18 (Wave 16 / W16-NM1, Item 266): AIR->NIR graphics Function Constant specialization contract,
# point_coord/base_instance sysvals, sampling completeness, and controlled 2D-array/depth2d opt-in guards.
#
#   check-stage3-air-nir-phase18     ALWAYS runs (no Mesa needed). Source/contract + loader C ASan/UBSan suite;
#                                    with MESA_DIR/MESA_BUILD set it also builds the dylib + harness, verifies the
#                                    exact 6 exports / 3 /usr/lib deps, and runs the full Phase 18 Mesa suite.
#   test-stage3-phase18              Alias for check-stage3-air-nir-phase18.
#   test-wave16-nm1                  Wave 16 W16-NM1 alias.
#   stage3-air-nir-phase18-dry-run   Runs the full Phase 18 suite only when MESA_DIR and MESA_BUILD are set;
#                                    skips cleanly (exit 0) otherwise. NEVER passes --live.
.PHONY: check-stage3-air-nir-phase18 test-stage3-phase18 test-wave16-nm1
check-stage3-air-nir-phase18:
	python3 -B tests/test_stage3_phase18_graphics.py
	@echo "check-stage3-air-nir-phase18: OK (AIR->NIR graphics FC contract, sysvals, sampling, 2D-array/depth2d guards)"

test-stage3-phase18: check-stage3-air-nir-phase18
test-wave16-nm1: check-stage3-air-nir-phase18

.PHONY: stage3-air-nir-phase18-dry-run
stage3-air-nir-phase18-dry-run:
	@if [ -z "$(MESA_DIR)" ] || [ -z "$(MESA_BUILD)" ]; then \
	    echo "stage3-air-nir-phase18-dry-run: set MESA_DIR and MESA_BUILD (see docs/STAGE3-AIR-NIR-POC.md §2); skipping."; \
	    exit 0; \
	else \
	    MESA_DIR=$(MESA_DIR) MESA_BUILD=$(MESA_BUILD) nice -n 15 python3 -B tests/test_stage3_phase18_graphics.py; \
	fi

# Stage 1B's standalone probe. It links the encoder and the live PhxBringup transport, so it can submit GPU work;
# the ONLY target that runs it here is `native-compute-probe-dry-run`, which passes --dry-run: the probe returns
# before the first IOKit call, so it encodes and walks the IB and opens no device. Never run the binary without
# --dry-run (or --no-gpu) from a build target: a live submit needs explicit owner approval and the hardware gate.
NATIVE_PROBE = build/tools/native_compute_probe
$(NATIVE_PROBE): tools/native_compute_probe.cpp src/nmplugin/nvmtl_pm4_phxn_transport.h \
        src/nmplugin/nvmtl_pm4_phxn_c.h src/nmplugin/nvmtl_pm4_phxn_c.c \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c \
        src/nmplugin/nvmtl_native_abi.h src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_gfx1103_vecadd_u32.h src/nmplugin/nvmtl_gfx1103_reduce_u32.h \
        src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32.h \
        src/nmplugin/nvmtl_gfx1103_matmul_f32.h src/nmplugin/nvmtl_gfx1103_matmul_f32_spv.h \
        src/nmplugin/nvmtl_gfx1103_conv2d_f32.h src/nmplugin/nvmtl_gfx1103_conv2d_f32_spv.h \
        src/nmplugin/nvmtl_gfx1103_reduce_f32.h src/nmplugin/nvmtl_gfx1103_reduce_f32_spv.h \
        src/phxbringup/PhxNativeABI.h Makefile
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_pm4_compute.c -o build/tools/nvmtl_pm4_compute.o
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_native_runtime.c -o build/tools/nvmtl_native_runtime.o
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_native_async.c -o build/tools/nvmtl_native_async.o
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_pm4_phxn_c.c -o build/tools/nvmtl_pm4_phxn_c.o
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Werror -Isrc/nmplugin -Isrc/phxbringup $< \
	    build/tools/nvmtl_pm4_compute.o build/tools/nvmtl_native_runtime.o \
	    build/tools/nvmtl_native_async.o build/tools/nvmtl_pm4_phxn_c.o \
	    -framework IOKit -framework CoreFoundation -o $@

# Offline: encode the proven dispatch and walk it with the CP's packet rules. Zero IOKit, zero GPU, zero sysctl.
.PHONY: native-compute-probe-dry-run
native-compute-probe-dry-run: $(NATIVE_PROBE)
	$(NATIVE_PROBE) --dry-run

# ---- Stage 1C: gfx1103 Wave32 ISA extraction -------------------------------------------------------------------
#
# Two halves, both offline with respect to the GPU. The C producer compiles a SPIR-V kernel with the project's own
# live RADV/ACO compiler and writes the VkPipelineCache blob plus the driver's statistics; it creates no queue and
# submits nothing. The Python parser reads those bytes back into ISA + COMPUTE_PGM_RSRC1/2/3 + the user-SGPR ABI and
# cross-checks every field against the driver's own statistics.
#
# The extracted headers are checked in, so the normal test build does not need the extractor or a GPU. Re-running the
# extraction is a deliberate act: `make radv-isa-extract` regenerates both headers from the live compiler.
# Vulkan headers for the extractor's producer half. Override with VULKAN_HEADERS=... on a host that keeps them
# elsewhere; the extraction itself is a deliberate, manual step, so this default only has to match the machine the
# headers were extracted on.
VULKAN_HEADERS ?= $(HOME)/gpu/Vulkan-Headers/include
RADV_ISA_EXTRACT = build/tools/radv_isa_extract
NATIVE_KERNELS = tools/native_compute_kernels
NATIVE_KERNEL_SPV_DIR = build/native_compute_kernels

$(RADV_ISA_EXTRACT): tools/radv_isa_extract.c Makefile
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -I$(VULKAN_HEADERS) $< -o $@

# The parser's own tests need no GPU, no Vulkan and no IOKit: they build a synthetic cache in the exact layout Mesa
# writes and assert the parser's refusals. This is the target `make test-core` can rely on.
.PHONY: radv-isa-extract-selftest
radv-isa-extract-selftest:
	python3 -I tools/radv_isa_extract.py --selftest

.PHONY: $(NATIVE_KERNEL_SPV_DIR)
$(NATIVE_KERNEL_SPV_DIR):
	@mkdir -p $@

# Compile the two reference kernels to SPIR-V. Needs glslc, which is part of the host toolchain, not of the GPU stack.
$(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.spv: $(NATIVE_KERNELS)/vecadd_u32.comp | $(NATIVE_KERNEL_SPV_DIR)
	glslc --target-env=vulkan1.2 -fshader-stage=comp $< -o $@

$(NATIVE_KERNEL_SPV_DIR)/wave32_reduce_u32.spv: $(NATIVE_KERNELS)/wave32_reduce_u32.comp | $(NATIVE_KERNEL_SPV_DIR)
	glslc --target-env=vulkan1.2 -fshader-stage=comp $< -o $@

# The C-initializer form glslc emits, which embed_spv_header.py wraps in a header.
$(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.spv.c: $(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.spv
	glslc --target-env=vulkan1.2 -fshader-stage=comp -mfmt=c $(NATIVE_KERNELS)/vecadd_u32.comp -o $@

# Regenerate the extracted headers from the live compiler. This is the one target that touches the ICD, and it still
# submits no GPU work (no queue, no BO, no vkQueueSubmit). Run it only when a kernel source or the compiler changes.
.PHONY: radv-isa-extract
radv-isa-extract: $(RADV_ISA_EXTRACT) $(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.spv \
                  $(NATIVE_KERNEL_SPV_DIR)/wave32_reduce_u32.spv
	RADV_PERFTEST=cswave32 $(RADV_ISA_EXTRACT) --spv $(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.spv \
	    --cache-out $(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.cache \
	    --stats-out $(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.stats.json
	python3 -I tools/radv_isa_extract.py --cache $(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.cache \
	    --stats $(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.stats.json \
	    --emit-header src/nmplugin/nvmtl_gfx1103_vecadd_u32.h --symbol nvmtl_gfx1103_vecadd_u32 \
	    --note "vecadd_u32: C[tid] = A[tid] + B[tid] for tid < count. USER_DATA_0:1 = A, 2:3 = B, 4:5 = C, 6 = count."
	@# The RADV benchmark runs the same SPIR-V, so keep its embedded copy in step with the kernel source.
	python3 -I tools/embed_spv_header.py --spv $(NATIVE_KERNEL_SPV_DIR)/vecadd_u32.spv \
	    --out src/nmplugin/nvmtl_gfx1103_vecadd_spv.h --symbol nvmtl_gfx1103_vecadd_spv \
	    --kernel tools/native_compute_kernels/vecadd_u32.comp
	RADV_PERFTEST=cswave32 $(RADV_ISA_EXTRACT) --spv $(NATIVE_KERNEL_SPV_DIR)/wave32_reduce_u32.spv \
	    --cache-out $(NATIVE_KERNEL_SPV_DIR)/wave32_reduce_u32.cache \
	    --stats-out $(NATIVE_KERNEL_SPV_DIR)/wave32_reduce_u32.stats.json
	python3 -I tools/radv_isa_extract.py --cache $(NATIVE_KERNEL_SPV_DIR)/wave32_reduce_u32.cache \
	    --stats $(NATIVE_KERNEL_SPV_DIR)/wave32_reduce_u32.stats.json \
	    --emit-header src/nmplugin/nvmtl_gfx1103_reduce_u32.h --symbol nvmtl_gfx1103_reduce_u32 \
	    --note "wave32_reduce_u32: 64-thread LDS tree reduction with barriers, two Wave32 waves. USER_DATA_0:1 = src, 2:3 = dst, 4 = count."

# Offline: encode both Stage 1C dispatches and walk them with the CP's packet rules. No IOKit, no GPU.
.PHONY: native-compute-probe-dry-run-stage1c
native-compute-probe-dry-run-stage1c: $(NATIVE_PROBE)
	$(NATIVE_PROBE) --mode vecadd --dry-run
	$(NATIVE_PROBE) --mode reduce --dry-run

# Offline: encode the Stage 2 Phase 1 batch (64 chained vecadd dispatches in ONE IB) and walk it with the CP's
# packet rules. Zero IOKit, zero GPU, zero sysctl. The live path is Phase 2 and needs owner approval.
.PHONY: native-compute-probe-dry-run-batch
native-compute-probe-dry-run-batch: $(NATIVE_PROBE)
	$(NATIVE_PROBE) --mode batch-vecadd --dry-run
	$(NATIVE_PROBE) --mode batch-vecadd --batch 16 --dry-run

# Stage 2C: encode the Set-0 descriptor-ABI dispatches and walk them with the CP's packet rules. Zero IOKit, zero
# GPU, zero sysctl. The live Set-0 run needs explicit owner approval, exactly like Stage 1B/1C/2.
.PHONY: native-compute-probe-dry-run-set0
native-compute-probe-dry-run-set0: $(NATIVE_PROBE)
	$(NATIVE_PROBE) --mode set0-vecadd --dry-run
	$(NATIVE_PROBE) --mode set0-batch-vecadd --batch 64 --dry-run
	$(NATIVE_PROBE) --mode set0-batch-vecadd --batch 16 --dry-run

# Stage 2D: offline encode + ABI classification + CP walk for the MPS-shaped Set-0 kernels and the async pipeline.
# Zero IOKit, zero GPU, zero sysctl.
.PHONY: native-compute-probe-dry-run-stage2d
native-compute-probe-dry-run-stage2d: $(NATIVE_PROBE)
	$(NATIVE_PROBE) --mode matmul --dry-run
	$(NATIVE_PROBE) --mode conv2d --dry-run
	$(NATIVE_PROBE) --mode reduce-f32 --dry-run
	$(NATIVE_PROBE) --mode async-pipeline --total 16 --inflight 16 --dry-run

# The RADV side of the Native-vs-RADV comparison. It runs the SAME vecadd_u32 SPIR-V the native path's ISA came
# from, through the same Mesa RADV build, and reports submit-to-fence latency over the same 4096-element workload.
# This one DOES submit GPU work: build it here, but only run it under owner approval, alongside the native probe.
RADV_BENCH = build/tools/native_compute_radv_bench
$(RADV_BENCH): tools/native_compute_radv_bench.cpp src/nmplugin/nvmtl_gfx1103_vecadd_spv.h \
        src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32_spv.h src/nmplugin/nvmtl_gfx1103_matmul_f32_spv.h \
        src/nmplugin/nvmtl_gfx1103_conv2d_f32_spv.h src/nmplugin/nvmtl_gfx1103_reduce_f32_spv.h Makefile
	@mkdir -p $(dir $@)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Werror -Isrc/nmplugin -I$(VULKAN_HEADERS) $< -o $@

.PHONY: native-compute-radv-bench-build
native-compute-radv-bench-build: $(RADV_BENCH)
	@echo "built $(RADV_BENCH); run it only with owner approval (it submits GPU work)"

# Stage 2D: standalone live Metal + MPS baseline (MPSMatrixMultiplication + MPSCNNConvolution). Build only; running
# it submits GPU work and needs owner approval and the Wave32 interlock env (NVMTL_COMPUTE_WAVE_SIZE=32,
# RADV_PERFTEST carrying cs_wave_size=32, NVMTL_ALLOW_NN=<this exact process name>).
MPS_BENCH = build/tools/native_compute_mps_bench
$(MPS_BENCH): tools/native_compute_mps_bench.mm Makefile
	@mkdir -p $(dir $@)
	xcrun clang++ -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
	    -F "$$(xcrun --show-sdk-path)/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks" \
	    -framework Metal -framework MetalPerformanceShaders -framework Foundation $< -o $@

.PHONY: native-compute-mps-bench-build
native-compute-mps-bench-build: $(MPS_BENCH)
	@echo "built $(MPS_BENCH); run it only with owner approval (it submits GPU work)"

# Stage 2D Phase 2A: real Metal API end-to-end harness (multi-kernel Set-0 MSL, chained dispatches, async multi-CB +
# MTLSharedEvent, blit/texture/indirect fallback, latency benchmark, fault/WindowServer sampling). Build only; running
# it submits GPU work and needs owner approval and the Wave32 interlock env (NVMTL_COMPUTE_WAVE_SIZE=32,
# RADV_PERFTEST carrying cs_wave_size=32; NVMTL_COMPUTE_BACKEND=radv for the baseline or =native post-swap).
METAL_E2E = build/tools/native_compute_metal_e2e
$(METAL_E2E): tools/native_compute_metal_e2e.mm src/nmplugin/nvmtl_compute_backend.h Makefile
	@mkdir -p $(dir $@)
	xcrun clang++ -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Isrc/nmplugin \
	    -framework Metal -framework Foundation $< -o $@

.PHONY: native-compute-metal-e2e-build
native-compute-metal-e2e-build: $(METAL_E2E)
	@echo "built $(METAL_E2E); run it only with owner approval (it submits GPU work)"

# P0 zero-copy: the 780M A/B benchmark (staged vs zero-copy 16-CB async batch). Build only; running it submits
# GPU work and needs owner approval. It never installs, signs or reloads a bundle/kext.
ZEROCOPY_BENCH = build/tools/native_compute_zerocopy_bench
$(ZEROCOPY_BENCH): tools/native_compute_zerocopy_bench.cpp src/nmplugin/nvmtl_pm4_phxn_c.h \
        src/nmplugin/nvmtl_pm4_phxn_c.c src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32.h src/phxbringup/PhxNativeABI.h Makefile
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_pm4_compute.c -o build/tools/nvmtl_pm4_compute_zc.o
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_pm4_gfx11_tex.c -o build/tools/nvmtl_pm4_gfx11_tex_zc.o
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_native_runtime.c -o build/tools/nvmtl_native_runtime_zc.o
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_native_async.c -o build/tools/nvmtl_native_async_zc.o
	$(CC) -std=c11 -O2 -Isrc/nmplugin -c src/nmplugin/nvmtl_pm4_phxn_c.c -o build/tools/nvmtl_pm4_phxn_c_zc.o
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Werror -Isrc/nmplugin -Isrc/phxbringup $< \
	    build/tools/nvmtl_pm4_compute_zc.o build/tools/nvmtl_pm4_gfx11_tex_zc.o build/tools/nvmtl_native_runtime_zc.o \
	    build/tools/nvmtl_native_async_zc.o build/tools/nvmtl_pm4_phxn_c_zc.o \
	    -framework IOKit -framework CoreFoundation -o $@

# RADV Metal reference for the P0 A/B table: 16-CB async vecadd_f32 at 4096 and 65536 elements on the live
# NVMTLDriver -> RADV path. Build only; running it submits GPU work and needs owner approval.
RADV_ASYNC16 = build/tools/native_compute_radv_async16_bench
$(RADV_ASYNC16): tools/native_compute_radv_async16_bench.mm Makefile
	@mkdir -p $(dir $@)
	xcrun clang++ -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation $< -o $@

.PHONY: native-compute-radv-async16-bench-build
native-compute-radv-async16-bench-build: $(RADV_ASYNC16)
	@echo "built $(RADV_ASYNC16); run it only with owner approval (it submits GPU work)"

.PHONY: native-compute-zerocopy-bench-build
native-compute-zerocopy-bench-build: $(ZEROCOPY_BENCH)
	@echo "built $(ZEROCOPY_BENCH); run it only with owner approval (it submits GPU work)"

# Stage 2D: regenerate the three Wave32 Set-0 kernel headers (ISA + SPIR-V) and the Set-0 vecadd SPIR-V header from
# the live RADV/ACO compiler. Offline with respect to the GPU (no queue, no submit); byte-identical across re-runs.
.PHONY: native-compute-kernels-extract-stage2d
native-compute-kernels-extract-stage2d: $(RADV_ISA_EXTRACT) $(NATIVE_KERNEL_SPV_DIR)
	@for k in matmul_f32 conv2d_f32 reduce_f32; do \
	  glslc --target-env=vulkan1.2 -fshader-stage=comp $(NATIVE_KERNELS)/$$k.comp -o $(NATIVE_KERNEL_SPV_DIR)/$$k.spv || exit 1; \
	done
	glslc --target-env=vulkan1.2 -fshader-stage=comp $(NATIVE_KERNELS)/vecadd_set0_u32.comp -o $(NATIVE_KERNEL_SPV_DIR)/vecadd_set0_u32.spv
	RADV_PERFTEST=cswave32 $(RADV_ISA_EXTRACT) --spv $(NATIVE_KERNEL_SPV_DIR)/matmul_f32.spv \
	    --cache-out $(NATIVE_KERNEL_SPV_DIR)/matmul_f32.cache --stats-out $(NATIVE_KERNEL_SPV_DIR)/matmul_f32.stats.json \
	    --set0-storage-buffers 3 --push-constant-bytes 48
	python3 -I tools/radv_isa_extract.py --cache $(NATIVE_KERNEL_SPV_DIR)/matmul_f32.cache \
	    --stats $(NATIVE_KERNEL_SPV_DIR)/matmul_f32.stats.json \
	    --emit-header src/nmplugin/nvmtl_gfx1103_matmul_f32.h --symbol nvmtl_gfx1103_matmul_f32 \
	    --note "matmul_f32: C = A * B for 128x128 fp32, 16x16 workgroup, LDS tiling + barrier(), Set-0 storage buffers 0=A 1=B 2=C + metal2vulkan 48-byte grid push constants."
	python3 -I tools/embed_spv_header.py --spv $(NATIVE_KERNEL_SPV_DIR)/matmul_f32.spv \
	    --out src/nmplugin/nvmtl_gfx1103_matmul_f32_spv.h --symbol nvmtl_gfx1103_matmul_f32_spv \
	    --kernel tools/native_compute_kernels/matmul_f32.comp
	RADV_PERFTEST=cswave32 $(RADV_ISA_EXTRACT) --spv $(NATIVE_KERNEL_SPV_DIR)/conv2d_f32.spv \
	    --cache-out $(NATIVE_KERNEL_SPV_DIR)/conv2d_f32.cache --stats-out $(NATIVE_KERNEL_SPV_DIR)/conv2d_f32.stats.json \
	    --set0-storage-buffers 4 --push-constant-bytes 48
	python3 -I tools/radv_isa_extract.py --cache $(NATIVE_KERNEL_SPV_DIR)/conv2d_f32.cache \
	    --stats $(NATIVE_KERNEL_SPV_DIR)/conv2d_f32.stats.json \
	    --emit-header src/nmplugin/nvmtl_gfx1103_conv2d_f32.h --symbol nvmtl_gfx1103_conv2d_f32 \
	    --note "conv2d_f32: 3x3 direct NCHW convolution C_in=16 C_out=16 H=32 W=32 pad=1 stride=1 + bias + ReLU, Set-0 storage buffers 0=input 1=weights 2=bias 3=output + 48-byte grid push constants."
	python3 -I tools/embed_spv_header.py --spv $(NATIVE_KERNEL_SPV_DIR)/conv2d_f32.spv \
	    --out src/nmplugin/nvmtl_gfx1103_conv2d_f32_spv.h --symbol nvmtl_gfx1103_conv2d_f32_spv \
	    --kernel tools/native_compute_kernels/conv2d_f32.comp
	RADV_PERFTEST=cswave32 $(RADV_ISA_EXTRACT) --spv $(NATIVE_KERNEL_SPV_DIR)/reduce_f32.spv \
	    --cache-out $(NATIVE_KERNEL_SPV_DIR)/reduce_f32.cache --stats-out $(NATIVE_KERNEL_SPV_DIR)/reduce_f32.stats.json \
	    --set0-storage-buffers 3 --push-constant-bytes 48
	python3 -I tools/radv_isa_extract.py --cache $(NATIVE_KERNEL_SPV_DIR)/reduce_f32.cache \
	    --stats $(NATIVE_KERNEL_SPV_DIR)/reduce_f32.stats.json \
	    --emit-header src/nmplugin/nvmtl_gfx1103_reduce_f32.h --symbol nvmtl_gfx1103_reduce_f32 \
	    --note "reduce_f32: sum + max over 65536 fp32 elements, 64-thread LDS tree reduction, 256 workgroup partials, Set-0 storage buffers 0=src 1=sums 2=maxs + 48-byte grid push constants."
	python3 -I tools/embed_spv_header.py --spv $(NATIVE_KERNEL_SPV_DIR)/reduce_f32.spv \
	    --out src/nmplugin/nvmtl_gfx1103_reduce_f32_spv.h --symbol nvmtl_gfx1103_reduce_f32_spv \
	    --kernel tools/native_compute_kernels/reduce_f32.comp
	python3 -I tools/embed_spv_header.py --spv $(NATIVE_KERNEL_SPV_DIR)/vecadd_set0_u32.spv \
	    --out src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32_spv.h --symbol nvmtl_gfx1103_vecadd_set0_u32_spv \
	    --kernel tools/native_compute_kernels/vecadd_set0_u32.comp

# radv-darwin BO handle returned twice (mesa-patches-build34/0009): the shim's bos[] table
# against a fake kext with PhxBringup's exact lowest-free-slot scan and a park hook inside
# BO_FREE. Self-contained (no Mesa checkout), CPU only. The suite build asserts the FIXED
# order (clear-then-free + dup-branch free); the counterexample targets below assert the
# unpatched order reproduces the TOCTOU and the kernel BO leak.
BO_DUP_TEST = tests/test_build34_bo_handle_dup.c
BO_DUP_SAN_FLAGS = -O1 -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fno-sanitize-recover=all
$(TEST_BIN_DIR)/test_build34_bo_handle_dup: $(BO_DUP_TEST) | $(TEST_BIN_DIR)
	$(CC) -std=gnu11 $(BO_DUP_SAN_FLAGS) -fsanitize=address,undefined -DBO_TABLE_EXPECT_PATCHED=1 $< -o $@

.PHONY: test-build34-bo-handle-dup test-build34-bo-handle-dup-tsan \
        test-build34-bo-handle-dup-before test-build34-bo-handle-dup-patch
test-build34-bo-handle-dup: $(TEST_BIN_DIR)/test_build34_bo_handle_dup
	$(TEST_BIN_DIR)/test_build34_bo_handle_dup
	python3 -B tests/test_build34_bo_handle_dup_patch.py

test-build34-bo-handle-dup-tsan:
	@mkdir -p $(TEST_BIN_DIR)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fno-sanitize-recover=all \
	    -fsanitize=thread -DBO_TABLE_EXPECT_PATCHED=1 $(BO_DUP_TEST) -o $(TEST_BIN_DIR)/test_build34_bo_handle_dup_tsan
	$(TEST_BIN_DIR)/test_build34_bo_handle_dup_tsan

# The before-half: the same test compiled in the unpatched order must reproduce the dup,
# the -EIO and the orphaned kernel BO (deterministically in test 1/2, under load in test 3).
test-build34-bo-handle-dup-before:
	@mkdir -p $(TEST_BIN_DIR)
	$(CC) -std=gnu11 $(BO_DUP_SAN_FLAGS) -fsanitize=address,undefined -DBO_TABLE_EXPECT_PATCHED=0 \
	    $(BO_DUP_TEST) -o $(TEST_BIN_DIR)/test_build34_bo_handle_dup_before
	$(TEST_BIN_DIR)/test_build34_bo_handle_dup_before 2>/tmp/bo-handle-dup-before.stderr
	@grep -q "kext returned BO handle .* twice" /tmp/bo-handle-dup-before.stderr && \
	    echo "counterexample: unpatched order prints 'kext returned BO handle N twice' (expected)"

test-build34-bo-handle-dup-patch:
	python3 -B tests/test_build34_bo_handle_dup_patch.py

$(TEST_BIN_DIR)/test_security_hardening: tests/security/test_security_hardening.cpp \
        src/phxbringup/PhxSecurityLimits.h src/phxbringup/PhxSecureToken.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -Isrc/phxbringup -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

# Item #85: SMCPhxSensor.kext's pure core (src/smcphx/phx_smc_math.h). Host-only: CPUID decode, the
# k10temp SMN word, the wrapping AMD RAPL counter and the AppleSMC sp78/sp96/flt wire bytes, under
# ASan + UBSan. The kext is built separately by src/smcphx/build.sh; no hardware is touched here.
$(TEST_BIN_DIR)/test_smcphx: tests/test_smcphx.cpp src/smcphx/phx_smc_math.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -Isrc/smcphx -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

.PHONY: test-smcphx
test-smcphx: $(TEST_BIN_DIR)/test_smcphx
	$(TEST_BIN_DIR)/test_smcphx

.PHONY: test-smcphx-fan
test-smcphx-fan:
	python3 -B tests/test_smcphx_fan.py

$(TEST_BIN_DIR)/test_nmtrust_policy: tests/security/test_nmtrust_policy.cpp \
        src/nmtrust/nmtrust_policy.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -Isrc/nmtrust -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

# Item #48: offline security regression suite. CPU only; no device, no live system. The v2 cases run against the
# core's simulator backend exactly as make test-core does.
.PHONY: test-windowserver-opt
test-windowserver-opt:
	python3 -B tests/test_windowserver_opt.py

.PHONY: test-security
test-security: $(TEST_BIN_DIR)/test_security_hardening $(TEST_BIN_DIR)/test_nmtrust_policy \
               build/core/test_v2_security
	$(TEST_BIN_DIR)/test_security_hardening
	$(TEST_BIN_DIR)/test_nmtrust_policy
	ASAN_OPTIONS=detect_leaks=0 build/core/test_v2_security
	python3 -B tests/security/test_file_safety.py
	python3 -B tests/test_sip_and_gfxoff_soak.py -v

test: $(TESTS) build/phx_surface_accept test-sysctl-oid-capacity $(TEST_BIN_DIR)/test_phx_pmf_core
	python3 -B tests/test_release_pci_matches.py
	python3 -B tests/test_render_surface_clear.py
	python3 -B tests/test_nmplugin_render_pass_integrity.py
	python3 -B tests/test_nmplugin_release_logging.py
	python3 -B tests/test_nmplugin_tess_wiring.py
	python3 -B tests/test_nmplugin_ws_mark_once.py
	python3 -B tests/test_windowserver_opt.py
	python3 -B tests/test_nmplugin_surface_epoch.py
	python3 -B tests/test_nmplugin_nocopy_mach_vm_alias.py
	python3 -B tests/test_nmplugin_surface_root_share.py
	python3 -B tests/test_nmplugin_surface_upgrade_liveness.py
	python3 -B tests/test_item265_hang_recovery_contract.py
	python3 -B tests/test_nmplugin_device_loss.py
	python3 -B tests/test_nmplugin_multisample_copy_guard.py
	python3 -B tests/test_nmplugin_metal_capabilities.py
	python3 -B tests/test_translator_pipeline.py
	python3 -B tests/test_nmplugin_packed_yuv422.py
	python3 -B tests/test_nmplugin_upload_ring.py
	python3 -B tests/test_nmplugin_cache_wiring.py
	python3 -B tests/test_nmplugin_app_profile_wiring.py
	python3 -B tests/test_nmplugin_nmxvt_registration.py
	python3 -B tests/test_nmplugin_wave_size.py
	python3 -B tests/test_stage3_air_nir_poc.py
	python3 -B tests/test_stage3_phase1.py
	python3 -B tests/test_stage3_phase2.py
	python3 -B tests/test_stage3_phase3.py
	python3 -B tests/test_stage3_phase4a.py
	python3 -B tests/test_stage3_phase4b.py
	python3 -B tests/test_stage3_phase5.py
	python3 -B tests/test_stage3_phase6.py
	python3 -B tests/test_stage3_phase7.py
	python3 -B tests/test_stage3_phase8.py
	python3 -B tests/test_stage3_phase9_graphics.py
	python3 -B tests/test_stage3_3d_fixtures.py
	python3 -B tests/test_stage3_phase11_tex85_gfx.py
	python3 -B tests/test_stage3_phase12_gfx_tex2darray.py
	python3 -B tests/test_stage3_phase13_tex3d_cube.py
	python3 -B tests/test_stage3_phase14_funcconst_bindless.py
	python3 -B tests/test_stage3_phase15_loader_unblock.py
	python3 -B tests/test_stage3_phase16_graphics_cache.py
	python3 -B tests/test_nmplugin_cswave32_mock.py
	python3 -B tests/test_build34_wait_deadline.py
	python3 -B tests/test_build34_ring_backpressure.py
	python3 -B tests/test_build34_startup_recovery.py
	python3 -B tests/test_build34_startup_host.py
	python3 -B tests/test_build34_vbl_resume_host.py
	python3 -B tests/test_build34_acpi_resume_host.py
	python3 -B tests/test_build34_r1b_resume_host.py
	python3 -B tests/test_build34_ring_pressure_trace.py
	python3 -B tests/test_build34_ring_pressure_evidence.py
	python3 -B tests/test_build34_r3_wait_overlap.py
	python3 -B tests/test_build34_r3_eop_evidence.py
	python3 -B tests/test_build34_r3_writeback_layout.py
	python3 -B tests/test_build34_present_profile.py
	python3 -B tests/test_build34_event_wait_benchmark.py
	python3 -B tests/test_build34_present_copy.py
	CXX="$(CXX)" python3 -B tests/test_build34_dcn_render_map.py
	CXX="$(CXX)" python3 -B tests/test_build34_dcn_exact_writer.py
	python3 -B tests/test_build34_dcn_render_write.py
	python3 -B tests/test_mesa_nominate_patch.py
	python3 -B tests/test_surface_span_and_noexec.py
	python3 -B tests/test_build34_dcn_radv_binding.py
	python3 -B tests/test_build34_present_copy_host.py
	python3 -B tests/test_build34_map_observation.py
	python3 -B tests/test_build34_dcn_mapper_observation.py
	CXX="$(CXX)" python3 -B tests/test_build34_dcn_mapper_probe.py
	python3 -B tests/test_build34_dcn_route_observation.py
	python3 -B tests/test_build34_uma_observation.py
	python3 -B tests/test_build34_uma_stage.py
	python3 -B tests/test_build34_bo_fence_retire.py
	python3 -B tests/test_build34_smu_pm.py
	python3 -B tests/test_build34_apu_mem_budgets.py
	python3 -B tests/test_bringup_failures.py
	python3 -B tests/test_phxctl_cli.py
	python3 -B tests/test_phxctl_mesboot_idle.py
	python3 -B tests/test_phx_boot_bringup.py
	python3 -B tests/test_phx_log_dump_cli.py
	python3 -B tests/test_phx_v2_startup.py
	python3 -B tests/test_v2_startup_stage.py
	python3 -B tests/test_v2_startup_cutover.py
	python3 -B tests/test_phx_power_tune.py
	python3 -B tests/test_phx_power_tune_pmf.py
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_pmf_core
	python3 -B tests/test_sip_and_gfxoff_soak.py -v
	python3 -B tests/test_phxcppc.py
	python3 -B tests/test_install_safety.py
	python3 -B tests/test_phxgpu_restore.py
	python3 -B tests/test_seamless_upgrade.py
	python3 -B tests/test_accelerator_selection.py
	python3 -B tests/test_build34_dcn_firmware_observation.py
	python3 -B tests/test_build34_dcn_firmware_observer_candidate.py
	python3 -B tests/test_build34_pci_irq_observation.py
	python3 -B tests/test_build34_pci_irq_candidate.py
	python3 -B tests/test_build34_pci_irq_scope.py
	python3 -B tests/test_build34_map_candidate.py
	python3 -B tests/test_build34_map_observer_host.py
	python3 -B tests/test_build34_exact_bootstrap_launcher.py
	python3 -B tests/test_build34_exact_bootstrap_once.py
	python3 -B tests/test_phx_vcndecode_tool.py
	python3 -B tests/test_phx_home_snapshot.py
	python3 -B tests/test_phx_surface_accept.py
	python3 -B tests/test_phxfb_sysctl_registration.py
	python3 -B tests/test_display_override.py
	python3 -B tests/test_phxfb_display_size_drr_wiring.py
	python3 -B tests/test_edp0_120hz_dml.py
	python3 -B tests/test_build34_vcn_uma_power_trial.py
	python3 -B tests/test_phx_frameflow.py
	python3 -B tests/test_a2_preflight_parse.py
	python3 -B tests/test_hello_pairing.py
	python3 -B tests/test_item251_native_telemetry.py
	python3 -B tests/test_smcphx_fan.py
	@echo "=== Running RDNA 3 Driver Unit Tests ==="
	@for t in $(TESTS); do \
		echo "Running $$t..."; \
		$$t || exit 1; \
	done
	@echo "All unit tests passed successfully!"

.PHONY: test-surface-pair
SURFACE_PAIR_PACKAGE ?= build/surface-pair-fix-a6b1496

test-surface-pair:
	PHX_TRIAL_PACKAGE="$(abspath $(SURFACE_PAIR_PACKAGE))" python3 -B tests/test_surface_trial_stage.py

fixtures:
	bash tools/fetch_test_firmware.sh tests/fixtures/phoenix

# Item #52: unified install / audit / upgrade / uninstall / rollback toolkit.
# Fully offline: a temporary fake root plus mocked kmutil/codesign/csrutil/
# diskutil/ocvalidate/launchctl/plutil, including mid-install rollback faults.
.PHONY: test-installer
test-installer:
	bash -n tools/nullarc-ctl.sh
	@for f in tools/launchd/*.sh tools/power/*.sh tools/security/verify_sip_trial.sh; do bash -n "$$f" || exit 1; done
	@for f in tools/launchd/*.plist; do plutil -lint "$$f" >/dev/null || exit 1; done
	python3 -B tests/test_nullarc_installer.py -v
	python3 -B tests/test_installer_v040.py -v
	python3 -B tests/test_seamless_upgrade.py -v
	python3 -B tests/test_sip_and_gfxoff_soak.py -v
	python3 -B tests/test_onboarding_setup_oc_patch.py -v
	python3 -B tests/test_installer_transaction.py -v

R3_PREBOOT_PCI_OUT ?= $(TEST_BIN_DIR)/r3-preboot-pci

.PHONY: test-build34-r3-preboot-pci
test-build34-r3-preboot-pci:
	@test -r "$(R3_PREBOOT_EDK2_INCLUDE)/Uefi.h" || { echo "Set R3_PREBOOT_EDK2_INCLUDE to the pinned EDK II MdePkg/Include"; exit 1; }
	mkdir -p "$(R3_PREBOOT_PCI_OUT)"
	clang -std=c11 -O1 -g -Wall -Wextra -Werror -fshort-wchar '-DEFIAPI=__attribute__((ms_abi))' \
		-fsanitize=address,undefined -fno-sanitize-recover=all -isystem "$(R3_PREBOOT_EDK2_INCLUDE)" \
		-isystem "$(R3_PREBOOT_EDK2_INCLUDE)/X64" -Itools tools/build34_r3_preboot_pci.c \
		tests/test_build34_r3_preboot_pci.c -o "$(R3_PREBOOT_PCI_OUT)/test_preboot_pci"
	"$(R3_PREBOOT_PCI_OUT)/test_preboot_pci"
	clang -std=c11 -O1 -g -Wall -Wextra -Werror -fshort-wchar '-DEFIAPI=__attribute__((ms_abi))' \
		-fsanitize=address,undefined -fno-sanitize-recover=all -isystem "$(R3_PREBOOT_EDK2_INCLUDE)" \
		-isystem "$(R3_PREBOOT_EDK2_INCLUDE)/X64" -Itools tools/build34_r3_preboot_capture.c \
		tests/test_build34_r3_preboot_capture.c -o "$(R3_PREBOOT_PCI_OUT)/test_preboot_capture"
	"$(R3_PREBOOT_PCI_OUT)/test_preboot_capture"
	clang -target x86_64-pc-windows-msvc -std=c11 -O2 -Wall -Wextra -Werror -fshort-wchar \
		-ffreestanding -fno-builtin -fno-stack-protector -isystem "$(R3_PREBOOT_EDK2_INCLUDE)" \
		-isystem "$(R3_PREBOOT_EDK2_INCLUDE)/X64" -c tools/build34_r3_preboot_pci.c \
		-o "$(R3_PREBOOT_PCI_OUT)/attribution.obj"

kext:
	@echo "Building PhxBringup.kext..."
	python3 tools/build_kext.py

clean:
	rm -rf build/

.PHONY: test-upstream34-layout
test-upstream34-layout:
	python3 tests/test_upstream34_layout.py -v

.PHONY: test-build34-uma-vram
test-build34-uma-vram: $(TEST_BIN_DIR)/test_build34_uma_vram $(TEST_BIN_DIR)/test_build34_uma_boot_map $(TEST_BIN_DIR)/test_phx_uma_pool
	$(TEST_BIN_DIR)/test_build34_uma_vram
	$(TEST_BIN_DIR)/test_build34_uma_boot_map
	$(TEST_BIN_DIR)/test_phx_uma_pool
	python3 -B tests/test_build34_uma_observation.py
	python3 -B tests/test_build34_uma_host_map.py
	python3 -B tests/test_build34_uma_stage.py
	python3 -B tests/test_build34_bo_fence_retire.py
	python3 -B tests/test_build34_smu_pm.py
	python3 -B tests/test_build34_apu_mem_budgets.py
	python3 -B tests/test_build34_combo_plan_a.py

$(TEST_BIN_DIR)/test_build34_uma_vram: tests/test_build34_uma_vram.cpp tools/build34_uma_vram.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(TEST_BIN_DIR)/test_build34_uma_boot_map: tests/test_build34_uma_boot_map.c tools/build34_uma_boot_map.c tools/build34_uma_boot_map.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Itools tests/test_build34_uma_boot_map.c tools/build34_uma_boot_map.c -o $@

# Actual integrated compute submit, with CPU fakes and no device frameworks.
.PHONY: test-upstream34-submit-memsync
test-upstream34-submit-memsync:
	python3 -B -m unittest discover -s tests -p test_upstream34_submit_memsync.py -v
	python3 -B tools/upstream34_layout/submit_memsync.py --out build/upstream34-submit-memsync-CPU-private

.PHONY: test-upstream34-mec-range
test-upstream34-mec-range:
	python3 -m unittest discover -s tests -p test_upstream34_mec_range_runner.py -v
	python3 tools/test_upstream34_mec_range.py --out build/upstream34-mec-range-host-private

.PHONY: test-upstream34-mec-runtime
test-upstream34-mec-runtime:
	python3 -m unittest discover -s tests -p test_upstream34_mec_runtime.py -v

.PHONY: test-upstream34-ib-preamble
test-upstream34-ib-preamble:
	python3 -m unittest discover -s tests -p test_upstream34_ib_preamble_runner.py -v
	python3 tools/test_upstream34_ib_preamble.py --out build/upstream34-ib-preamble-host-private

# Actual pinned Mesa source is required; this never links a GPU/IOKit backend.
.PHONY: test-upstream34-radv-ib-tail
test-upstream34-radv-ib-tail:
	@test -n "$(MESA_SOURCE)" || (echo "Set MESA_SOURCE to the verified matching Mesa source"; exit 2)
	python3 tools/test_build34_radv_ib_tail.py --mesa-source "$(MESA_SOURCE)" --out build/upstream34-radv-ib-tail-host-private

# Pinned actual Mesa sync provider, CPU callbacks only; no native/GPU backend.
.PHONY: test-build34-exact-completion
test-build34-exact-completion:
	@test -n "$(MESA_SOURCE)" || (echo "Set MESA_SOURCE to the verified matching Mesa source"; exit 2)
	@test -n "$(EXACT_COMPLETION_OUT)" || (echo "Set EXACT_COMPLETION_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_completion.py --mesa-source "$(MESA_SOURCE)" --out "$(EXACT_COMPLETION_OUT)"

# Separate source-only R3 sweep prerequisite; no production opt-in or GPU work.
.PHONY: test-build34-exact-multitarget
test-build34-exact-multitarget:
	@test -n "$(MESA_SOURCE)" || (echo "Set MESA_SOURCE to the verified matching Mesa source"; exit 2)
	@test -n "$(EXACT_MULTITARGET_OUT)" || (echo "Set EXACT_MULTITARGET_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_multitarget.py --mesa-source "$(MESA_SOURCE)" --out "$(EXACT_MULTITARGET_OUT)"

.PHONY: test-build34-exact-cs-dependencies
test-build34-exact-cs-dependencies:
	@test -n "$(MESA_SOURCE)" || (echo "Set MESA_SOURCE to the verified matching Mesa source"; exit 2)
	@test -n "$(EXACT_CS_OUT)" || (echo "Set EXACT_CS_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_cs_dependencies.py --mesa-source "$(MESA_SOURCE)" --out "$(EXACT_CS_OUT)"

# Unintegrated native ownership contract prototype; no driver/GPU execution.
.PHONY: test-build34-exact-ownership
test-build34-exact-ownership:
	@test -n "$(EXACT_OWNERSHIP_OUT)" || (echo "Set EXACT_OWNERSHIP_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_ownership.py --out "$(EXACT_OWNERSHIP_OUT)"

# Staged real native callsites, CPU doubles only; never builds a kernel image.
.PHONY: test-build34-exact-submit
test-build34-exact-submit:
	@test -n "$(EXACT_SUBMIT_OUT)" || (echo "Set EXACT_SUBMIT_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_submit.py --out "$(EXACT_SUBMIT_OUT)"

# Actual staged power/stop/wave-kill invalidation; CPU doubles, no kext build.
.PHONY: test-build34-exact-lifecycle
test-build34-exact-lifecycle:
	@test -n "$(EXACT_LIFECYCLE_OUT)" || (echo "Set EXACT_LIFECYCLE_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_lifecycle.py --out "$(EXACT_LIFECYCLE_OUT)"

# Selected native callback lifetimes and non-reclaiming stop; CPU threads only.
.PHONY: test-build34-exact-callbacks
test-build34-exact-callbacks:
	@test -n "$(EXACT_CALLBACKS_OUT)" || (echo "Set EXACT_CALLBACKS_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_callbacks.py --out "$(EXACT_CALLBACKS_OUT)"

# Staged exact client closure/BO retention; finite CPU doubles, no kext build.
.PHONY: test-build34-exact-client-lifetime
test-build34-exact-client-lifetime:
	@test -n "$(EXACT_CLIENT_OUT)" || (echo "Set EXACT_CLIENT_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_client_lifetime.py --out "$(EXACT_CLIENT_OUT)"

# Staged target observation; reader injection is CPU-only, default hardware binding absent.
.PHONY: test-build34-exact-observer
test-build34-exact-observer:
	@test -n "$(EXACT_OBSERVER_OUT)" || (echo "Set EXACT_OBSERVER_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_observer.py --out "$(EXACT_OBSERVER_OUT)"

# Embedded registry/provider binding; CPU-only, no native request or kext build.
.PHONY: test-build34-exact-binding
test-build34-exact-binding:
	@test -n "$(EXACT_BINDING_OUT)" || (echo "Set EXACT_BINDING_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_binding.py --out "$(EXACT_BINDING_OUT)"

# Staged owned-ticket wait fallback; CPU-only, no native selector or hardware reader.
.PHONY: test-build34-exact-wait
test-build34-exact-wait:
	@test -n "$(EXACT_WAIT_OUT)" || (echo "Set EXACT_WAIT_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_wait.py --out "$(EXACT_WAIT_OUT)"

# Original low-dword reconstruction arithmetic; no native or device reader.
.PHONY: test-build34-exact-fence32
test-build34-exact-fence32:
	@test -n "$(EXACT_FENCE32_OUT)" || (echo "Set EXACT_FENCE32_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_fence32.py --out "$(EXACT_FENCE32_OUT)"

# Wait-pinned receipt acknowledgement; CPU-only, no native selector or reclaimer.
.PHONY: test-build34-exact-ack
test-build34-exact-ack:
	@test -n "$(EXACT_ACK_OUT)" || (echo "Set EXACT_ACK_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_ack.py --out "$(EXACT_ACK_OUT)"

# Proposed exact-mode CS shapes; actual Mesa call chain with CPU ops only.
.PHONY: test-build34-exact-cs-shape
test-build34-exact-cs-shape:
	@test -n "$(MESA_SOURCE)" -a -n "$(EXACT_CS_SHAPE_OUT)" || (echo "Set MESA_SOURCE and fresh EXACT_CS_SHAPE_OUT"; exit 2)
	python3 -B tools/test_build34_exact_cs_shape.py --mesa-source "$(MESA_SOURCE)" --out "$(EXACT_CS_SHAPE_OUT)"

# Actual Mesa completion/ACK cache with CPU session callbacks, no native binding.
.PHONY: test-build34-exact-transport
test-build34-exact-transport:
	@test -n "$(MESA_SOURCE)" -a -n "$(EXACT_TRANSPORT_OUT)" || (echo "Set MESA_SOURCE and fresh EXACT_TRANSPORT_OUT"; exit 2)
	python3 -B tools/test_build34_exact_transport.py --mesa-source "$(MESA_SOURCE)" --out "$(EXACT_TRANSPORT_OUT)"

.PHONY: test-build34-r3-mesa-wire
test-build34-r3-mesa-wire:
	@test -n "$(MESA_SOURCE)" -a -n "$(R3_MESA_WIRE_OUT)" || (echo "Set MESA_SOURCE and fresh R3_MESA_WIRE_OUT"; exit 2)
	python3 -B tools/test_build34_r3_mesa_wire.py --mesa-source "$(MESA_SOURCE)" --out "$(R3_MESA_WIRE_OUT)"

.PHONY: test-build34-r3-mesa-iokit
test-build34-r3-mesa-iokit:
	@test -n "$(MESA_SOURCE)" -a -n "$(R3_MESA_IOKIT_OUT)" || (echo "Set MESA_SOURCE and fresh R3_MESA_IOKIT_OUT"; exit 2)
	python3 -B tools/test_build34_r3_mesa_wire.py --iokit --mesa-source "$(MESA_SOURCE)" --out "$(R3_MESA_IOKIT_OUT)"

.PHONY: test-build34-r3-mesa-drm
test-build34-r3-mesa-drm:
	@test -n "$(MESA_SOURCE)" -a -n "$(R3_MESA_DRM_OUT)" || (echo "Set MESA_SOURCE and fresh R3_MESA_DRM_OUT"; exit 2)
	python3 -B tools/test_build34_r3_mesa_wire.py --drm --mesa-source "$(MESA_SOURCE)" --out "$(R3_MESA_DRM_OUT)"

.PHONY: test-build34-r3-mesa-exact-open
test-build34-r3-mesa-exact-open:
	@test -n "$(MESA_SOURCE)" -a -n "$(R3_MESA_EXACT_OPEN_OUT)" || (echo "Set MESA_SOURCE and fresh R3_MESA_EXACT_OPEN_OUT"; exit 2)
	python3 -B tools/test_build34_r3_mesa_wire.py --exact-open --mesa-source "$(MESA_SOURCE)" --out "$(R3_MESA_EXACT_OPEN_OUT)"

.PHONY: test-build34-r3-radv-entry
test-build34-r3-radv-entry:
	@test -n "$(MESA_SOURCE)" -a -n "$(R3_RADV_ENTRY_OUT)" || (echo "Set MESA_SOURCE and fresh R3_RADV_ENTRY_OUT"; exit 2)
	python3 -B tools/test_build34_r3_mesa_wire.py --radv-entry --mesa-source "$(MESA_SOURCE)" --out "$(R3_RADV_ENTRY_OUT)"

# Staged native full-receipt dispatch with C peer, CPU objects only.
.PHONY: test-build34-exact-receipt
test-build34-exact-receipt:
	@test -n "$(EXACT_RECEIPT_OUT)" || (echo "Set EXACT_RECEIPT_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_receipt.py --out "$(EXACT_RECEIPT_OUT)"

# Source-only complete-token submit/wait/ACK with CPU objects; never a kext.
.PHONY: test-build34-exact-submit-receipt
test-build34-exact-submit-receipt:
	@test -n "$(EXACT_SUBMIT_RECEIPT_OUT)" || (echo 'Set EXACT_SUBMIT_RECEIPT_OUT to a fresh ignored -private build directory'; exit 2)
	python3 -B tools/test_build34_exact_submit_receipt.py --out "$(EXACT_SUBMIT_RECEIPT_OUT)"

# Staged raw-dword/window callsites with CPU bytes, never device or kernel code.
.PHONY: test-build34-exact-window
test-build34-exact-window:
	@test -n "$(EXACT_WINDOW_OUT)" || (echo 'Set EXACT_WINDOW_OUT to a fresh ignored -private build directory'; exit 2)
	python3 -B tools/test_build34_exact_window.py --out "$(EXACT_WINDOW_OUT)"

# A1 CPU-only regressions. These targets never load the plugin or submit GPU work.
$(TEST_BIN_DIR)/test_nmplugin_sampler_key: tests/test_nmplugin_sampler_key.m src/nmplugin/nvmtl_sampler_key.h Makefile | $(TEST_BIN_DIR)
	xcrun clang -O1 -g -Wall -Wextra -Werror -fobjc-arc -fblocks \
		-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		tests/test_nmplugin_sampler_key.m -framework Foundation -o $@

.PHONY: test-nmplugin-sampler-key test-nmplugin-surface-key test-nmplugin-nocopy-mach-vm-alias test-nmplugin-surface-epoch test-nmplugin-descriptor-mask test-nmplugin-refresh-surface-publish test-nmplugin-metal-capabilities test-nmplugin-packed-yuv422
test-nmplugin-sampler-key: $(TEST_BIN_DIR)/test_nmplugin_sampler_key
	./$(TEST_BIN_DIR)/test_nmplugin_sampler_key

# CPU-only packed YCbCr 4:2:2 contract, production mapping audit and fixtures.
# Never creates a Vulkan or Metal device.
test-nmplugin-packed-yuv422:
	python3 -B tests/test_nmplugin_packed_yuv422.py

$(TEST_BIN_DIR)/test_nmplugin_desc_array: tests/test_nmplugin_desc_array.c src/nmplugin/nvmtl_spirv_desc.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
		-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-Isrc/nmplugin tests/test_nmplugin_desc_array.c -o $@

.PHONY: test-nmplugin-desc-array
test-nmplugin-desc-array: $(TEST_BIN_DIR)/test_nmplugin_desc_array
	./$(TEST_BIN_DIR)/test_nmplugin_desc_array

# CPU-only acceleration-structure descriptor binding and fail-closed capability
# contract (Item #70 Stage 1B). No Vulkan instance, device or GPU work.
$(TEST_BIN_DIR)/test_nmplugin_rt_descriptors: tests/test_nmplugin_rt_descriptors.c \
        src/nmplugin/nvmtl_rt_desc.h src/nmplugin/nvmtl_spirv_desc.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -DVK_NO_PROTOTYPES \
		-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I"$(RTPROBE_VULKAN_INCLUDE)" -Isrc/nmplugin tests/test_nmplugin_rt_descriptors.c -o $@

.PHONY: test-nmplugin-rt-descriptors
test-nmplugin-rt-descriptors: $(TEST_BIN_DIR)/test_nmplugin_rt_descriptors
	./$(TEST_BIN_DIR)/test_nmplugin_rt_descriptors

test-nmplugin-surface-key:
	python3 tests/test_nmplugin_surface_key.py

test-nmplugin-nocopy-mach-vm-alias:
	python3 -B tests/test_nmplugin_nocopy_mach_vm_alias.py

test-nmplugin-descriptor-mask:
	python3 tests/test_nmplugin_descriptor_mask.py

test-nmplugin-refresh-surface-publish:
	python3 -B tests/test_nmplugin_refresh_surface_publish.py

# CPU-only conservative capability contract and RADV query-path checks.
# Never creates a Vulkan or Metal device.
test-nmplugin-metal-capabilities:
	python3 -B tests/test_nmplugin_metal_capabilities.py

# RDNA3 hardware ray tracing probe (tools/rtprobe): CPU-only analytic tests and
# shader/header asset checks. The live probe itself needs the 780M and is run by
# `make rtprobe` plus the documented environment; it is never part of `make test`.
$(TEST_BIN_DIR)/test_rtprobe_analytic: tests/test_rtprobe_analytic.c tools/rtprobe/rtprobe_analytic.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		-fno-sanitize-recover=all -fno-omit-frame-pointer $< -o $@

.PHONY: test-rtprobe-analytic test-rtprobe-assets
test-rtprobe-analytic: $(TEST_BIN_DIR)/test_rtprobe_analytic
	./$(TEST_BIN_DIR)/test_rtprobe_analytic

test-rtprobe-assets:
	python3 -B tests/test_rtprobe_assets.py

# Metal end-to-end ray-tracing probe (tools/rtprobe/mtl_rt_probe.m). This target
# only compiles it against the macOS SDK; the live run is a separate, Wave32-
# interlocked step (`make mtl-rtprobe` plus the documented environment).
$(TEST_BIN_DIR)/mtl_rt_probe: tools/rtprobe/mtl_rt_probe.m tools/rtprobe/rtprobe_analytic.h Makefile | $(TEST_BIN_DIR)
	xcrun clang -O1 -g -fobjc-arc -Wall -Wextra -Werror -Itools/rtprobe \
		tools/rtprobe/mtl_rt_probe.m -framework Foundation -framework Metal -o $@

.PHONY: mtl-rtprobe test-mtl-rtprobe-assets
mtl-rtprobe: $(TEST_BIN_DIR)/mtl_rt_probe
test-mtl-rtprobe-assets:
	python3 -B tests/test_mtl_rtprobe_assets.py

RTPROBE_VULKAN_INCLUDE ?= $(HOME)/gpu/Vulkan-Headers/include
RTPROBE_VULKAN_LIB ?= /Library/GPUBundles/nvmtl/libvulkan.1.4.362.dylib

.PHONY: rtprobe
rtprobe:
	tools/rtprobe/build.sh "$(RTPROBE_VULKAN_INCLUDE)" "$(RTPROBE_VULKAN_LIB)"

# CPU-only Metal vertex-amplification -> Vulkan multiview mapping contract.
# Never creates a Vulkan or Metal device.
$(TEST_BIN_DIR)/test_nmplugin_vertex_amplification: tests/test_nmplugin_vertex_amplification.c src/nmplugin/nvmtl_vertex_amplification.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		-fno-sanitize-recover=all -fno-omit-frame-pointer $< -o $@

.PHONY: test-nmplugin-vertex-amplification
test-nmplugin-vertex-amplification: $(TEST_BIN_DIR)/test_nmplugin_vertex_amplification
	./$(TEST_BIN_DIR)/test_nmplugin_vertex_amplification

# Item 169: CPU-only tessellation synthesizer (TCS/VS SPIR-V) and patch-draw
# bounds validation. Synthetic SPIR-V fixtures only: no Vulkan/Metal/GPU, no
# shader cache read, and no live probe.
$(TEST_BIN_DIR)/test_nmplugin_tess_synth: tests/test_nmplugin_tess_synth.c \
        src/nmplugin/nvmtl_tess_synth.h src/nmplugin/nvmtl_tess_draw.h \
        src/nmplugin/nvmtl_sample_positions.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		-fno-sanitize-recover=all -fno-omit-frame-pointer -Isrc/nmplugin $< -o $@

.PHONY: test-nmplugin-tess-synth test-nmplugin-tess-wiring
test-nmplugin-tess-synth: $(TEST_BIN_DIR)/test_nmplugin_tess_synth
	./$(TEST_BIN_DIR)/test_nmplugin_tess_synth

test-nmplugin-tess-wiring:
	python3 -B tests/test_nmplugin_tess_wiring.py

# Item 174 (P5-5): CPU-only SceneKit / VFX sRGB + ShaderWrite mutable storage
# view, dimension-matched dummy storage pool, and G12 multi-pipeline / 4x MSAA
# + DEPTH32F state isolation. Synthetic fixtures only; no Vulkan/Metal/GPU.
$(TEST_BIN_DIR)/test_nmplugin_srgb_storage_compat: tests/test_nmplugin_srgb_storage_compat.c \
        src/nmplugin/nvmtl_srgb_storage_compat.h src/nmplugin/nvmtl_spirv_desc.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		-fno-sanitize-recover=all -fno-omit-frame-pointer -Isrc/nmplugin $< -o $@

.PHONY: test-nmplugin-srgb-storage-compat test-nmplugin-srgb-storage-wiring
test-nmplugin-srgb-storage-compat: $(TEST_BIN_DIR)/test_nmplugin_srgb_storage_compat
	./$(TEST_BIN_DIR)/test_nmplugin_srgb_storage_compat

test-nmplugin-srgb-storage-wiring:
	python3 -B tests/test_nmplugin_srgb_storage_wiring.py

# Item 76 translator pipeline: pinned-source build script, LGPL patch series,
# and (when a candidate dylib is staged) CPU-only B-29/B-36 SPIR-V translation.
# Never loads the live bundle and never submits GPU work.
.PHONY: test-translator-pipeline test-translator-dry-run
test-translator-pipeline:
	python3 -B tests/test_translator_pipeline.py

test-translator-dry-run:
	tools/translator/build-translator.sh --dry-run

# Live OpenGL (GL-over-Metal -> NVMTL -> RADV) offscreen probe: shader, texture,
# depth test, MSAA resolve, sRGB and a legacy 2.1 context. Needs a live GPU.
GLFBO_PROBE_OUT ?= build/glfbo_probe
$(GLFBO_PROBE_OUT): tools/mtlprobe/glfbo_probe.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g $< -framework OpenGL -o $@

.PHONY: glfbo-probe
glfbo-probe: $(GLFBO_PROBE_OUT)

.PHONY: test-nmplugin-video-decode
test-nmplugin-video-decode: $(TEST_BIN_DIR)/test_nmplugin_video_decode_gate
	./$(TEST_BIN_DIR)/test_nmplugin_video_decode_gate
	python3 -B tests/test_nmplugin_nmxvt_registration.py

# Selector 23 surface-share suites: the client state machine, Hello decode, production publish chain, the plugin
# glue's provider/two-phase/grant-refcounting paths, the nomination seam, the export/import span rule and the
# Shared-BO non-exec policy. All offline (fake kernel / CPU fixtures; no device, kext or Metal/Vulkan object).
SURFSHARE_TESTS = test_surf_share_client test_surf_share_hello_decode test_surf_share_publish \
                  test_nvmtl_publish test_surf_share_renegotiate test_surf_share_two_phase \
                  test_phx_surf_provider test_surf_share_lifecycle test_mesa_nominate \
                  test_mesa_shared_noexec test_surf_export_span

.PHONY: test-nmplugin-surfshare
test-nmplugin-surfshare: $(addprefix $(TEST_BIN_DIR)/,$(SURFSHARE_TESTS))
	@for t in $(SURFSHARE_TESTS); do echo "Running $(TEST_BIN_DIR)/$$t..."; ./$(TEST_BIN_DIR)/$$t || exit 1; done
	@echo "test-nmplugin-surfshare: OK ($(words $(SURFSHARE_TESTS)) suites)"

.PHONY: test-nmplugin-surfshare-lifecycle
test-nmplugin-surfshare-lifecycle:
	python3 -B tests/test_nmplugin_surfshare_lifecycle.py

.PHONY: test-nmplugin-surface-epoch
test-nmplugin-surface-epoch:
	python3 -B tests/test_nmplugin_surface_epoch.py

# Wave 9A (W9-WS): shared root backing per (IOSurfaceID, plane) across descriptor variants; root-map helpers and
# descriptor-alias builder extracted from NVMTLDevice.m and exercised with CPU/IOSurface doubles (ASan/UBSan).
.PHONY: test-nmplugin-surface-root-share test-surface-upgrade-liveness test-item265-hang-recovery-contract
test-nmplugin-surface-root-share:
	python3 -B tests/test_nmplugin_surface_root_share.py

test-item265-hang-recovery-contract:
	python3 -B tests/test_item265_hang_recovery_contract.py

# Item 265 P2: rapid multi-generation surface backing upgrades under in-flight command buffers (real
# NVMTLDevice.m functions over doubles; ASan/UBSan).
test-surface-upgrade-liveness:
	python3 -B tests/test_nmplugin_surface_upgrade_liveness.py

.PHONY: test-nmplugin-cache-integrity
test-nmplugin-cache-integrity: $(TEST_BIN_DIR)/test_nmplugin_cache_integrity
	./$(TEST_BIN_DIR)/test_nmplugin_cache_integrity

.PHONY: test-nmplugin-cache-wiring
test-nmplugin-cache-wiring:
	python3 -B tests/test_nmplugin_cache_wiring.py

.PHONY: test-nmplugin-wave-size
test-nmplugin-wave-size:
	python3 -B tests/test_nmplugin_wave_size.py

.PHONY: test-nmplugin-descriptor-array
test-nmplugin-descriptor-array: $(TEST_BIN_DIR)/test_nmplugin_desc_array
	./$(TEST_BIN_DIR)/test_nmplugin_desc_array

.PHONY: test-nmplugin-device-loss
test-nmplugin-device-loss:
	python3 -B tests/test_nmplugin_device_loss.py

.PHONY: test-nmplugin-app-profile-wiring
test-nmplugin-app-profile-wiring:
	python3 -B tests/test_nmplugin_app_profile_wiring.py

# Narrow plugin PR backports: Foundation/POSIX only, no Metal device creation.
.PHONY: test-upstream34-plugin-prs
test-upstream34-plugin-prs:
	python3 tests/test_upstream34_plugin_prs.py

.PHONY: test-nmplugin-surface-commit-wait
test-nmplugin-surface-commit-wait:
	python3 tests/test_nmplugin_surface_commit_wait.py

.PHONY: test-nmplugin-callback-event-deadlock
test-nmplugin-callback-event-deadlock:
	python3 -B tests/test_nmplugin_callback_event_deadlock.py

.PHONY: test-nmplugin-release-logging
test-nmplugin-release-logging:
	python3 -B tests/test_nmplugin_release_logging.py

# Extracted production wait method with CPU-only clocks/fences; no IOKit backend.
.PHONY: test-build34-wait-deadline
test-build34-wait-deadline:
	python3 -B tests/test_build34_wait_deadline.py

.PHONY: test-nmplugin-render-surface-clear
test-nmplugin-render-surface-clear:
	python3 -B tests/test_render_surface_clear.py

.PHONY: test-nmplugin-render-pass-integrity
test-nmplugin-render-pass-integrity:
	python3 -B tests/test_nmplugin_render_pass_integrity.py

$(TEST_BIN_DIR)/test_upstream34_alias_policy: tests/test_upstream34_alias_policy.cpp src/phxaccel/PhxHardwarePolicy.hpp Makefile | $(TEST_BIN_DIR)
	$(CXX) -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
		-fno-sanitize-recover=all -fno-omit-frame-pointer $< -o $@

.PHONY: test-upstream34-framebuffer
test-upstream34-framebuffer: $(TEST_BIN_DIR)/test_upstream34_alias_policy
	./$(TEST_BIN_DIR)/test_upstream34_alias_policy
	python3 tests/test_upstream34_framebuffer.py

$(TEST_BIN_DIR)/test_upstream34_panel_timing: tests/test_upstream34_panel_timing.cpp src/phxaccel/accel/phx_panel_timing.h Makefile | $(TEST_BIN_DIR)
	$(CXX) -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
		-fno-sanitize-recover=all -fno-omit-frame-pointer $< -o $@

.PHONY: test-upstream34-panel-timing
test-upstream34-panel-timing: $(TEST_BIN_DIR)/test_upstream34_panel_timing
	./$(TEST_BIN_DIR)/test_upstream34_panel_timing
	python3 tests/test_upstream34_panel_callbacks.py

.PHONY: check-build34-scanout-mode
check-build34-scanout-mode:
	xcrun swift tools/build34_scanout_mode_gate.swift

# CPU clock/scheduler doubles only; never initializes or submits to a GPU.
.PHONY: test-build34-vbl-scheduling
test-build34-vbl-scheduling:
	python3 -B tests/test_build34_vbl_scheduling.py

# Read-only complete-cache policy comparison; no installation or GPU use.
.PHONY: test-build34-cache-metadata
test-build34-cache-metadata:
	python3 -B tests/test_build34_cache_metadata.py

# Source-only R3 global snapshot and actual VMID methods; CPU doubles only.
.PHONY: test-build34-exact-global
test-build34-exact-global:
	@test -n "$(EXACT_GLOBAL_OUT)" || (echo "Set EXACT_GLOBAL_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_global.py --out "$(EXACT_GLOBAL_OUT)"

# Actual staged VM lifecycle methods with CPU IOKit/page-walker/register doubles.
.PHONY: test-build34-exact-vm-lifetime
test-build34-exact-vm-lifetime:
	@test -n "$(EXACT_VM_OUT)" || (echo "Set EXACT_VM_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_vm_lifetime.py --out "$(EXACT_VM_OUT)"

.PHONY: test-build34-exact-bo-lifetime
test-build34-exact-bo-lifetime:
	@test -n "$(EXACT_BO_OUT)" || (echo "Set EXACT_BO_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_bo_lifetime.py --out "$(EXACT_BO_OUT)"

.PHONY: test-build34-exact-legacy-close
test-build34-exact-legacy-close:
	@test -n "$(EXACT_CLOSE_OUT)" || (echo "Set EXACT_CLOSE_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_legacy_close.py --out "$(EXACT_CLOSE_OUT)"

.PHONY: test-build34-exact-close
test-build34-exact-close:
	@test -n "$(EXACT_CLIENT_CLOSE_OUT)" || (echo "Set EXACT_CLIENT_CLOSE_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_close.py --out "$(EXACT_CLIENT_CLOSE_OUT)"

.PHONY: test-build34-exact-cpu-fences
test-build34-exact-cpu-fences:
	@test -n "$(EXACT_CPU_FENCES_OUT)" || (echo "Set EXACT_CPU_FENCES_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_cpu_fences.py --out "$(EXACT_CPU_FENCES_OUT)"

.PHONY: test-build34-exact-watchdog
test-build34-exact-watchdog:
	@test -n "$(EXACT_WATCHDOG_OUT)" || (echo "Set EXACT_WATCHDOG_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_watchdog.py --out "$(EXACT_WATCHDOG_OUT)"

.PHONY: test-build34-exact-service-timer
test-build34-exact-service-timer:
	@test -n "$(EXACT_SERVICE_TIMER_OUT)" || (echo "Set EXACT_SERVICE_TIMER_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_service_timer.py --out "$(EXACT_SERVICE_TIMER_OUT)"

# Complete native source/object check only; private timer KPI admission must refuse.
.PHONY: test-build34-exact-native-sdk
test-build34-exact-native-sdk:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed matching SDK checkout"; exit 2)
	@test -n "$(KDK)" || (echo "Set KDK to the current OS version/build's KDK"; exit 2)
	@test -n "$(EXACT_NATIVE_SDK_OUT)" || (echo "Set EXACT_NATIVE_SDK_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_native_sdk.py --sdk "$(KERNEL_SDK)" --kdk "$(KDK)" --out "$(EXACT_NATIVE_SDK_OUT)"

# Public timer CPU/native-object prerequisite only, never a kernel candidate.
.PHONY: test-build34-exact-public-timer
test-build34-exact-public-timer:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed matching SDK checkout"; exit 2)
	@test -n "$(KDK)" || (echo "Set KDK to the current OS version/build's KDK"; exit 2)
	@test -n "$(EXACT_PUBLIC_TIMER_OUT)" || (echo "Set EXACT_PUBLIC_TIMER_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_public_timer.py --sdk "$(KERNEL_SDK)" --kdk "$(KDK)" --out "$(EXACT_PUBLIC_TIMER_OUT)"

# Raw-debug/queue ownership CPU/native-object prerequisite, never a kernel candidate.
.PHONY: test-build34-exact-raw-handoff
test-build34-exact-raw-handoff:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed SDK checkout"; exit 2)
	@test -n "$(KDK)" || (echo "Set KDK to the current OS version/build's KDK"; exit 2)
	@test -n "$(EXACT_RAW_HANDOFF_OUT)" || (echo "Set EXACT_RAW_HANDOFF_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_raw_handoff.py --sdk "$(KERNEL_SDK)" --kdk "$(KDK)" --out "$(EXACT_RAW_HANDOFF_OUT)"

# Native-factory CPU/native-object prerequisite only; no deployment or GPU work.
.PHONY: test-build34-exact-factory
test-build34-exact-factory:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed SDK checkout"; exit 2)
	@test -n "$(KDK)" || (echo "Set KDK to the current OS version/build's KDK"; exit 2)
	@test -n "$(EXACT_FACTORY_OUT)" || (echo "Set EXACT_FACTORY_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_exact_factory.py --sdk "$(KERNEL_SDK)" --kdk "$(KDK)" --out "$(EXACT_FACTORY_OUT)"

.PHONY: test-build34-exact-open
test-build34-exact-open:
	@test -n "$(KERNEL_SDK)" -a -n "$(KDK)" -a -n "$(EXACT_OPEN_OUT)" || (echo "Set KERNEL_SDK, KDK and fresh EXACT_OPEN_OUT"; exit 2)
	python3 -B tools/test_build34_exact_open.py --sdk "$(KERNEL_SDK)" --kdk "$(KDK)" --out "$(EXACT_OPEN_OUT)"

# Mapper resolver header compile only; produces a nonloadable SDK object.
.PHONY: test-build34-dcn-mapper-native
test-build34-dcn-mapper-native:
	@test -n "$(KERNEL_SDK)" -a -n "$(KDK)" -a -n "$(DCN_MAPPER_NATIVE_OUT)" || (echo "Set KERNEL_SDK, KDK and fresh DCN_MAPPER_NATIVE_OUT"; exit 2)
	python3 -B tools/test_build34_dcn_mapper_probe_native.py --sdk "$(KERNEL_SDK)" --kdk "$(KDK)" --out "$(DCN_MAPPER_NATIVE_OUT)"

# Passive mapping-metadata preparation only; never a kernel candidate/GPU test.
.PHONY: test-build34-map-observation
test-build34-map-observation:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed SDK checkout"; exit 2)
	@test -n "$(KDK)" || (echo "Set KDK to the current OS version/build's KDK"; exit 2)
	@test -n "$(MAP_OBSERVATION_OUT)" || (echo "Set MAP_OBSERVATION_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/test_build34_map_observation.py --sdk "$(KERNEL_SDK)" --kdk "$(KDK)" --out "$(MAP_OBSERVATION_OUT)"

# Mapping-only observer on accepted R1b; offline build, no installation/GPU work.
.PHONY: build-build34-map-candidate
build-build34-map-candidate:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed SDK checkout"; exit 2)
	@test -n "$(MAP_CANDIDATE_OUT)" || (echo "Set MAP_CANDIDATE_OUT to a fresh private worktree build path"; exit 2)
	python3 -B tools/build34_map_candidate.py --sdk "$(KERNEL_SDK)" --out "$(MAP_CANDIDATE_OUT)"
	python3 -B tests/test_phx_vcn40_tool.py
	python3 -B tests/test_upstream34_vcn_power.py
	python3 -B tests/test_build34_vcn_power_trial.py

# ---- phx_core: the NVRM-style core over the phx_os_* contract (gate targets; append-only) --------------------------
# src/phxbringup/core is pure C++17 with no IOKit outside backend_iokit.cpp. The pinned PhxBringup.cpp is never
# touched: the core is built and tested beside it. The targets below are offline (no kext is loaded, nothing is
# installed) and are NOT part of `all` / `test`, except `test-sysctl-oid-capacity` (KI-11), which `test` also runs.
#
#   make check-arch         G1: the architecture rules (tools/check_core_arch.py) -- needs KERNEL_SDK for R7 / R8
#   make test-core          G2: tests/core under ASan + UBSan (leaks: the sim's own counter; LSan is unsupported on macOS)
#   make test-core-tsan     G3: tests/core/tsan_* under ThreadSanitizer (0 races)
#   make kext-v2-compile    G4: core/{mm,vm,sched,ip} + backend_iokit under build.sh's kernel flags, linked as a kext;
#                           imports audited against the LIVE kext's import table (380 symbols) AND against the live
#                           /System/Library/KernelCollections/BootKernelExtensions.kc export table, frames measured,
#                           no C++ runtime / STL
#
# KERNEL_SDK is the reviewed kernel SDK checkout (the same variable build.sh and the staging tools take).

CORE_DIR       := src/phxbringup/core
CORE_TEST_DIR  := tests/core
CORE_BIN_DIR   := build/core
SDKROOT_PATH   := $(shell xcrun --show-sdk-path 2>/dev/null)
CORE_LIBCXX    := $(SDKROOT_PATH)/usr/include/c++/v1

# G2 / G3: no RTTI, no exceptions, the sim backend, and the SDK's libc++ headers by -isystem so the core's own
# -nostdinc++ discipline is not confused with the tests' (the tests are ordinary C++ and may use std::).
CORE_CXXFLAGS := -std=c++17 -fno-rtti -fno-exceptions -Wall -Wextra -Werror -DPHX_OS_SIM \
                 -isystem $(CORE_LIBCXX) -I$(CORE_TEST_DIR) -I$(CORE_DIR) -Isrc/phxbringup \
                 -Isrc/phxbringup/v2
CORE_COMMON_C  := src/common/phx_ctx_recovery.c
CORE_COMMON_O  := $(CORE_BIN_DIR)/phx_ctx_recovery.o
CORE_SIM       := $(CORE_DIR)/backend_sim.cpp $(wildcard $(CORE_DIR)/mm/*.cpp) \
                  $(wildcard $(CORE_DIR)/vm/*.cpp) $(wildcard $(CORE_DIR)/sched/*.cpp) \
                  $(filter-out $(CORE_DIR)/ip/boot_fw_embedded.cpp,$(wildcard $(CORE_DIR)/ip/*.cpp)) $(filter-out $(CORE_DIR)/vcn/phx_vcn_embedded_fw.cpp,$(wildcard $(CORE_DIR)/vcn/*.cpp)) \
                  $(CORE_COMMON_O)

$(CORE_COMMON_O): $(CORE_COMMON_C) src/common/phx_ctx_recovery.h | $(CORE_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/common -c $< -o $@

CORE_COMMON_O_TSAN := $(CORE_BIN_DIR)/phx_ctx_recovery_tsan.o
$(CORE_COMMON_O_TSAN): $(CORE_COMMON_C) src/common/phx_ctx_recovery.h | $(CORE_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=thread -Isrc/common -c $< -o $@

CORE_COMMON_O_CLEAN := $(CORE_BIN_DIR)/phx_ctx_recovery_clean.o
$(CORE_COMMON_O_CLEAN): $(CORE_COMMON_C) src/common/phx_ctx_recovery.h | $(CORE_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -g -Isrc/common -c $< -o $@

CORE_UNIT_TESTS := test_os_iface_sim test_bo_table test_uma_pool test_zombie_retire \
                   test_s4_save_restore test_budgets test_lock_order test_pinned_parity test_gpuvm \
                   test_submit_golden test_watchdog test_softreset test_ip_lifecycle test_pm_gate \
                   test_fault_capture test_v2_abi_parity test_smu13_dpm test_smu13_dpm_san \
                   test_smu13_power_limit \
                   test_surface_share test_surface_ready test_surface_binding test_v2_security \
                   test_vcn_abi test_vcn_ring test_vcn_device test_vcn_bounds test_vcn_stage5a test_vcn_arena \
                   test_vcn_coherent_pt test_vcn_vm test_vcn_gpuvm test_v2_vram_telemetry test_v2_gfxoff \
                   test_item74_uma_bo_stress test_item74_gpuvm_isolation test_item74_hang_recovery \
                   test_mes11_bootstrap test_fw_stage_bootstrap test_phase2_integration \
                   test_sysctl_oid_capacity test_smu13_throttler_diag \
                   test_gfx11_reset test_softreset_liveness test_bo_table_spill \
                   test_log_ring test_pt_refusal_accounting
CORE_UNIT_TESTS += test_k3_fault_isolation
CORE_UNIT_TESTS += test_k2_priority_sched
CORE_UNIT_TESTS += test_k1_mm_gpuvm
CORE_UNIT_TESTS += test_phx_pm_policy
CORE_UNIT_TESTS += test_phx_selfstart_policy test_boot_fw_embedded test_boot_fw_stub
CORE_TSAN_TESTS := tsan_bo_churn tsan_uma_churn tsan_sched_vm_churn tsan_fault_churn tsan_pm_gate_churn \
                   tsan_gpuvm_prepare tsan_vcn_churn tsan_log_ring tsan_k3_fault_isolation tsan_k2_priority_sched tsan_k1_mm_gpuvm

# G6: the pinned driver's doBoCreate / doBoFree / doGemVa, sliced verbatim from the UMA-STAGED source (what the
# live kext runs, made by tools/build34_uma_stage.py from the pinned file), for test_pinned_parity.
# The slice is written by tools/check_core_arch.py --write-pinned-slice.
$(CORE_BIN_DIR)/pinned_slice_body.inc: src/phxbringup/PhxBringup.cpp tools/build34_uma_stage.py \
                                              tools/check_core_arch.py | $(CORE_BIN_DIR)
	python3 -B tools/check_core_arch.py --write-pinned-slice $@

# ... and its ring scheduler's queue code for test_submit_golden (the same refusal of a PhxBringup.cpp that is
# not the pinned file).
$(CORE_BIN_DIR)/pinned_sched_body.inc: src/phxbringup/PhxBringup.cpp tools/build34_uma_stage.py \
                                       tools/check_core_arch.py | $(CORE_BIN_DIR)
	python3 -B tools/check_core_arch.py --slice sched --write-pinned-slice $@

$(CORE_BIN_DIR)/test_submit_golden: tests/core/test_submit_golden.cpp $(CORE_SIM) $(wildcard tests/core/*.h) \
                                    $(wildcard $(CORE_DIR)/*.h) $(CORE_BIN_DIR)/pinned_sched_body.inc | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $< $(CORE_SIM) -lpthread -o $@

$(CORE_BIN_DIR)/test_pinned_parity: tests/core/test_pinned_parity.cpp $(CORE_SIM) $(wildcard tests/core/*.h) \
                                    $(wildcard $(CORE_DIR)/*.h) $(CORE_BIN_DIR)/pinned_slice_body.inc | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $< $(CORE_SIM) -lpthread -o $@

CORE_TEST_DEPS := $(CORE_SIM) $(wildcard tests/core/*.h) $(wildcard $(CORE_DIR)/*.h) $(wildcard $(CORE_DIR)/mm/*.h) \
                  $(wildcard $(CORE_DIR)/sched/*.h) $(wildcard $(CORE_DIR)/ip/*.h) $(wildcard $(CORE_DIR)/vcn/*.h) \
                  $(wildcard src/phxbringup/*.h) src/common/phx_ctx_recovery.h

# The strict-aliasing regression (live 6CDF4F65): built at -O2 with the compiler's default -fstrict-aliasing and
# deliberately WITHOUT the kernel's -fno-strict-aliasing, so a transfer() that stores through `uint32_t *` into
# SmuMetrics_t constant-folds its uint16_t fields to the zero from `Metrics m{}` and this test fails. It is the same
# optimizer decision the live -Os kext made; -O2 makes it deterministic on the host toolchain.
# No sanitizer here, on purpose: ASan/UBSan instrumentation suppresses that TBAA decision (verified: the old
# type-punning transfer passes under both and fails only clean), and the gate exists to see the optimizer's choice.
# test_smu13_dpm_san below builds the same source WITH ASan+UBSan for memory-safety coverage.
$(CORE_BIN_DIR)/test_smu13_dpm: tests/core/test_smu13_dpm.cpp $(CORE_TEST_DEPS) $(CORE_COMMON_O_CLEAN) | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -O2 -fstrict-aliasing -g $< $(filter-out $(CORE_COMMON_O),$(CORE_SIM)) $(CORE_COMMON_O_CLEAN) -lpthread -o $@

$(CORE_BIN_DIR)/test_smu13_dpm_san: tests/core/test_smu13_dpm.cpp $(CORE_TEST_DEPS) | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O2 -fstrict-aliasing -g $< $(CORE_SIM) -lpthread -o $@

# The opt-in power-limit leveling's WIRE behaviour. Compiled with the opcode gate FORCED OPEN
# (PHX_POWER_LIMIT_OPCODES_VERIFIED=1) so the transmit path exists in this binary only: the production build and
# test_smu13_dpm keep it closed and prove a valid request sends nothing. This proves the sequence order
# (STAPM, fPPT, sPPT), the mW argument, and the fail-closed abort on a refused or timed-out message -- things
# that cannot be shown while the gate is shut, and that must be right before anyone opens it.
$(CORE_BIN_DIR)/test_smu13_power_limit: tests/core/test_smu13_power_limit.cpp $(CORE_TEST_DEPS) | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -DPHX_POWER_LIMIT_OPCODES_VERIFIED=1 \
	  -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $< $(CORE_SIM) -lpthread -o $@

$(CORE_BIN_DIR)/test_phase2_integration: tests/core/test_phase2_integration.cpp $(CORE_TEST_DEPS) \
        src/common/phx_hw_profiles.c src/common/phx_hw_profiles.h \
        src/common/phx_vram_policy.c src/common/phx_vram_policy.h \
        src/common/phx_machine_quirks.c src/common/phx_machine_quirks.h \
        src/phxaccel/accel/phx_panel_size.h src/nmplugin/nvmtl_completion.h src/nmplugin/nvmtl_ctx_resilience.h | $(CORE_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/common -c src/common/phx_hw_profiles.c -o $(CORE_BIN_DIR)/phx_hw_profiles_p2.o
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/common -c src/common/phx_vram_policy.c -o $(CORE_BIN_DIR)/phx_vram_policy_p2.o
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/common -c src/common/phx_machine_quirks.c -o $(CORE_BIN_DIR)/phx_machine_quirks_p2.o
	$(CXX) $(CORE_CXXFLAGS) -Isrc/common -Isrc/phxaccel/accel -Isrc/nmplugin -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $< $(CORE_SIM) \
	    $(CORE_BIN_DIR)/phx_hw_profiles_p2.o $(CORE_BIN_DIR)/phx_vram_policy_p2.o $(CORE_BIN_DIR)/phx_machine_quirks_p2.o -lpthread -o $@

.PHONY: test-phase2-integration
test-phase2-integration: $(CORE_BIN_DIR)/test_phase2_integration
	ASAN_OPTIONS=detect_leaks=0 $(CORE_BIN_DIR)/test_phase2_integration

$(CORE_BIN_DIR)/test_%: tests/core/test_%.cpp $(CORE_TEST_DEPS) | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $< $(CORE_SIM) -lpthread -o $@

$(CORE_BIN_DIR)/test_phx_pm_policy: tests/core/test_phx_pm_policy.cpp src/phxbringup/core/pm/phx_pm_policy.cpp | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g -Isrc/phxbringup/core/pm $^ -o $@

$(CORE_BIN_DIR)/test_phx_selfstart_policy: tests/core/test_phx_selfstart_policy.cpp src/phxbringup/core/boot/phx_selfstart_policy.cpp | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $^ -o $@

BOOT_FW_HEADER ?= $(CORE_BIN_DIR)/synth_boot_fw_generated.h

$(CORE_BIN_DIR)/synth_boot_fw_generated.h: tools/firmware/gen_boot_fw_header.py | $(CORE_BIN_DIR)
	python3 -c 'from pathlib import Path; files=(("psp_13_0_4_toc.bin",2560),("gc_11_0_1_pfp.bin",263424),("gc_11_0_1_me.bin",263424),("gc_11_0_1_mec.bin",268160),("sdma_6_0_1.bin",34560),("gc_11_0_1_mes_2.bin",266976),("gc_11_0_1_mes1.bin",235600),("gc_11_0_1_imu.bin",132352),("gc_11_0_1_rlc.bin",157040)); root=Path("$(CORE_BIN_DIR)/synth-fw"); root.mkdir(parents=True,exist_ok=True); [(root/name).write_bytes(bytes([16+i])*size) for i,(name,size) in enumerate(files)]'
	python3 tools/firmware/gen_boot_fw_header.py --fw-dir $(CORE_BIN_DIR)/synth-fw --output $@

$(CORE_BIN_DIR)/test_boot_fw_embedded: tests/core/test_boot_fw_embedded.cpp src/phxbringup/core/ip/boot_fw_embedded.cpp $(BOOT_FW_HEADER) | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -DPHX_BOOT_FW_HEADER_INCLUDED -include $(BOOT_FW_HEADER) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $(filter %.cpp,$^) -lz -o $@

$(CORE_BIN_DIR)/test_boot_fw_stub: tests/core/test_boot_fw_embedded.cpp src/phxbringup/core/ip/boot_fw_embedded.cpp | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $^ -lz -o $@

$(CORE_BIN_DIR)/tsan_%: tests/core/tsan_%.cpp $(CORE_TEST_DEPS) $(CORE_COMMON_O_TSAN) | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=thread -O1 -g $< $(filter-out $(CORE_COMMON_O),$(CORE_SIM)) $(CORE_COMMON_O_TSAN) -lpthread -o $@

$(CORE_BIN_DIR):
	mkdir -p $@

.PHONY: check-arch
check-arch:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed SDK checkout"; exit 2)
	python3 -B tools/check_core_arch.py --kernel-sdk "$(KERNEL_SDK)"

.PHONY: test-core test-sysctl-oid-capacity
test-core: $(addprefix $(CORE_BIN_DIR)/,$(CORE_UNIT_TESTS))
	@for t in $(CORE_UNIT_TESTS); do ASAN_OPTIONS=detect_leaks=0 $(CORE_BIN_DIR)/$$t || exit 1; done
	@echo "test-core: OK ($(words $(CORE_UNIT_TESTS)) tests, ASan + UBSan; test_smu13_dpm is the -O2 TBAA gate)"

# KI-11 (Wave 8A W8-K1): standalone entry, also a prerequisite of `test` and of the unified offline CI catalog.
test-sysctl-oid-capacity: $(CORE_BIN_DIR)/test_sysctl_oid_capacity
	ASAN_OPTIONS=detect_leaks=0 $(CORE_BIN_DIR)/test_sysctl_oid_capacity

.PHONY: test-core-tsan
test-core-tsan: $(addprefix $(CORE_BIN_DIR)/,$(CORE_TSAN_TESTS))
	@for t in $(CORE_TSAN_TESTS); do $(CORE_BIN_DIR)/$$t || exit 1; done
	@echo "test-core-tsan: OK ($(words $(CORE_TSAN_TESTS)) tests, ThreadSanitizer, 0 races)"

# G4: build.sh's kernel flags plus the core's frame cap, then a real kext link and the undefined-symbol audit.
# Every translation unit of core/{backend_iokit,mm,vm,sched,ip}: the pure layers in dependency order, the one
# backend last. (backend_iokit.cpp is the only file here that includes an OS header.)
# -fno-strict-aliasing is XNU/Linux kernel build hygiene, defence in depth: the typed table copies in the core are
# TBAA-clean by construction and the -O2 test_smu13_dpm gate proves it with strict aliasing enabled.
CORE_KERNEL_SRCS := $(sort $(wildcard $(CORE_DIR)/mm/*.cpp) $(wildcard $(CORE_DIR)/vm/*.cpp) \
                           $(wildcard $(CORE_DIR)/sched/*.cpp) $(filter-out $(CORE_DIR)/ip/boot_fw_embedded.cpp,$(wildcard $(CORE_DIR)/ip/*.cpp)) \
                           $(wildcard $(CORE_DIR)/vcn/*.cpp)) $(CORE_DIR)/backend_iokit.cpp
CORE_KERNEL_OBJS := $(CORE_KERNEL_SRCS)
CORE_KEXT_DIR    := build/core-kext
CORE_KEXT_CXXFLAGS := -arch x86_64 -mmacosx-version-min=11.0 -mkernel -fno-builtin -fno-common -nostdinc \
    -I$(KERNEL_SDK)/Headers -I$(CORE_DIR) -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -Os \
    -Wall -std=c++17 -fapple-kext -fno-rtti -fno-exceptions -fno-strict-aliasing -Wextra -Werror \
    -Wframe-larger-than=1024 -Werror=atomic-memory-ordering

.PHONY: kext-v2-compile
kext-v2-compile:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed SDK checkout"; exit 2)
	rm -rf $(CORE_KEXT_DIR) && mkdir -p $(CORE_KEXT_DIR)
	clang -x c -arch x86_64 -mmacosx-version-min=11.0 -mkernel -fno-builtin -fno-common -nostdinc \
    -I$(KERNEL_SDK)/Headers -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -Os -Wall \
    -c src/phxbringup/kmod_info.c -o $(CORE_KEXT_DIR)/kmod_info.o
	clang -x c -std=c11 -arch x86_64 -mmacosx-version-min=11.0 -mkernel -fno-builtin -fno-common -nostdinc \
    -I$(KERNEL_SDK)/Headers -Isrc/common -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -Os \
    -fno-strict-aliasing -Wall -Wextra -Werror -Wframe-larger-than=1024 \
    -c src/common/phx_ctx_recovery.c -o $(CORE_KEXT_DIR)/phx_ctx_recovery.o
	set -e; for src in $(CORE_KERNEL_OBJS); do \
    obj=$(CORE_KEXT_DIR)/$$(basename $$src .cpp).o; \
    echo "CC  $$src"; \
    clang++ $(CORE_KEXT_CXXFLAGS) -c $$src -o $$obj; \
  done
	clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext \
    -L$(KERNEL_SDK)/Library/x86_64 -lkmod -lcc_kext $(CORE_KEXT_DIR)/kmod_info.o \
    $(CORE_KEXT_DIR)/phx_ctx_recovery.o \
    $(addprefix $(CORE_KEXT_DIR)/,$(notdir $(CORE_KERNEL_OBJS:.cpp=.o))) -o $(CORE_KEXT_DIR)/core_v2
	@echo "---- audit: the pure core reaches the OS only through phx_os_*; every backend import is one the live kext imports (or is named and justified); no C++ runtime / STL; every frame <= 1024 B"
	@python3 -B tools/check_core_arch.py --audit-kext $(CORE_KEXT_DIR) --kernel-sdk "$(KERNEL_SDK)"
	@echo "kext-v2-compile: OK ($(CORE_KEXT_DIR)/core_v2)"

# G4b: the v2 shell as a signed kext bundle, then K1-K5 over the bundle itself (frames, no C++ runtime, the three
# bundle files and a valid signature, the instruction invariants, and every import exported by the live KC).
# macOS only (plutil): the offline test of the phx-power-tune LaunchDaemon and its v2 startup gate.
.PHONY: test-phx-power-tune
test-phx-power-tune:
	python3 -B tests/test_phx_power_tune.py

# Item 245: pure PhxPmfCore host unit test under ASan + UBSan (no IOKit, no hardware).
$(TEST_BIN_DIR)/test_phx_pmf_core: tests/test_phx_pmf_core.cpp src/phxcppc/PhxPmfCore.cpp \
        src/phxcppc/PhxPmfCore.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -Isrc/phxcppc -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g \
	        tests/test_phx_pmf_core.cpp src/phxcppc/PhxPmfCore.cpp -o $@

.PHONY: test-phx-pmf-core
test-phx-pmf-core: $(TEST_BIN_DIR)/test_phx_pmf_core
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_pmf_core
	@echo "test-phx-pmf-core: OK"

# Item 245: full offline PMF/ACPI guard suite (core + resident daemon + existing PhxCPPC/power-tune).
.PHONY: test-phx-pmf
test-phx-pmf: test-phx-pmf-core
	python3 -B tests/test_phx_power_tune_pmf.py
	python3 -B tests/test_phx_power_tune.py
	python3 -B tests/test_phxcppc.py
	@echo "test-phx-pmf: OK"

$(CORE_BIN_DIR)/test_gfxoff_sdma0: tests/test_gfxoff_sdma0.cpp $(CORE_TEST_DEPS) src/phxbringup/v2/PhxV2Tables.h | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $< $(CORE_SIM) -lpthread -o $@

$(CORE_BIN_DIR)/test_sdma6_recovery: tests/test_sdma6_recovery.cpp $(CORE_TEST_DEPS) src/phxbringup/v2/PhxV2Tables.h | $(CORE_BIN_DIR)
	$(CXX) $(CORE_CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g $< $(CORE_SIM) -lpthread -o $@

.PHONY: test-sdma6-recovery
test-sdma6-recovery: $(CORE_BIN_DIR)/test_sdma6_recovery
	ASAN_OPTIONS=detect_leaks=0 $(CORE_BIN_DIR)/test_sdma6_recovery
	python3 -B tests/test_gfxoff_soak_compat.py -v
	@echo "test-sdma6-recovery: OK"

.PHONY: test-gfxoff-sdma0
test-gfxoff-sdma0: $(CORE_BIN_DIR)/test_gfxoff_sdma0 $(CORE_BIN_DIR)/test_v2_gfxoff $(CORE_BIN_DIR)/test_sdma6_recovery
	ASAN_OPTIONS=detect_leaks=0 $(CORE_BIN_DIR)/test_gfxoff_sdma0
	ASAN_OPTIONS=detect_leaks=0 $(CORE_BIN_DIR)/test_v2_gfxoff
	ASAN_OPTIONS=detect_leaks=0 $(CORE_BIN_DIR)/test_sdma6_recovery
	python3 -B tests/test_gfxoff_sdma0_shell.py -v
	python3 -B tests/test_gfxoff_soak_compat.py -v
	python3 -B tests/test_p12_sdma6_gfxoff_soak.py -v
	@echo "test-gfxoff-sdma0: OK (SMU13 EDC_GFX transient policy, A/B report, live key probe)"

# Offline: the launchd cutover across two boots with a fake launchctl and a temporary root.
.PHONY: test-v2-startup-cutover
test-v2-startup-cutover:
	python3 -B tests/test_v2_startup_cutover.py

.PHONY: kext-v2-bundle
kext-v2-bundle:
	@test -n "$(KERNEL_SDK)" || (echo "Set KERNEL_SDK to the reviewed SDK checkout"; exit 2)
	sh src/phxbringup/v2/build.sh "$(KERNEL_SDK)"
	python3 -B tools/check_core_arch.py --audit-kext-bundle src/phxbringup/build/v2-private/PhxBringup.kext \
	  --kernel-sdk "$(KERNEL_SDK)"
	@echo "kext-v2-bundle: OK (build/v2-private/PhxBringup.kext)"

# The build36 v2 surface packages: rebuilds the loaded-B20053A6 control from d182b769, the DCN candidate
# (zc set 62b959f..2334d73 + latch patch 4f18e1f), the v2 shell and its 1027188 control; verifies every pinned
# SHA-256/UUID and the import delta, then writes build/phx30/{manifest.json,README.txt}. Offline: it writes only
# under build/ and never installs, loads, reboots or changes EFI/AuxKC/NVRAM/launchd.
.PHONY: build36-surface-package
build36-surface-package:
	@test -n "$(KERNEL_SDK_REPO)" || (echo "Set KERNEL_SDK_REPO to the MacKernelSDK checkout"; exit 2)
	python3 -B tools/build36_surface_package.py --sdk-repo "$(KERNEL_SDK_REPO)"
	@echo "build36-surface-package: OK (build/phx30)"

# Local AI safety wrapper: offline interlock/report tests, no GPU dependency.
.PHONY: test-ai
test-ai:
	python3 -B -m unittest discover -s tests/ai -p 'test_*.py' -v

# Live 780M device audit and runtime Wave32 proof (requires the Build34 stack).
.PHONY: audit-ai
audit-ai:
	tools/ai/nullarc-ai.sh audit

# Bounded, Wave32-interlocked Metal/MPS sanity probe (tools/ai/phx_mtl_audit.m).
# Compiling needs only the macOS SDK; --wave/--mps refuse to dispatch unless the
# Wave32 interlock and clean Phx counters are present.
PHX_MTL_AUDIT_OUT ?= build/ai/phx_mtl_audit
$(PHX_MTL_AUDIT_OUT): tools/ai/phx_mtl_audit.m Makefile
	mkdir -p $(dir $@)
	xcrun clang -O1 -g -fobjc-arc -Wall -Wextra -Werror \
		tools/ai/phx_mtl_audit.m -framework Foundation -framework Metal \
		-framework MetalPerformanceShaders -o $@

.PHONY: phx-mtl-audit test-phx-mtl-audit-assets
phx-mtl-audit: $(PHX_MTL_AUDIT_OUT)
test-phx-mtl-audit-assets:
	python3 -B tests/test_phx_mtl_audit_assets.py

# ---- VCN 4.0.2 VideoToolbox hardware decode + encode plugin (libphxvcnvt.dylib) ----
VCN_SAN = -fsanitize=address,undefined -fno-sanitize-recover=all

VCN_TESTS = $(TEST_BIN_DIR)/test_rdna3_vcn_firmware \
        $(TEST_BIN_DIR)/test_phx_vcn40 \
        $(TEST_BIN_DIR)/test_phx_vcn_msg \
        $(TEST_BIN_DIR)/test_phx_vcn_queue \
        $(TEST_BIN_DIR)/test_phx_vcn_session \
        $(TEST_BIN_DIR)/test_phx_bitstream \
        $(TEST_BIN_DIR)/test_phx_h264_parser \
        $(TEST_BIN_DIR)/test_phx_h264_vcn \
        $(TEST_BIN_DIR)/test_phx_h264_pipeline \
        $(TEST_BIN_DIR)/test_phx_hevc_parser \
        $(TEST_BIN_DIR)/test_phx_hevc_vcn \
        $(TEST_BIN_DIR)/test_phx_hevc_pipeline \
        $(TEST_BIN_DIR)/test_phx_vcn_vram_device \
        $(TEST_BIN_DIR)/test_phx_vt_routing \
        $(TEST_BIN_DIR)/test_phx_vcn_transport \
        $(TEST_BIN_DIR)/test_phx_vcn_abi \
        $(TEST_BIN_DIR)/test_phx_vcn_coherent_arena \
        $(TEST_BIN_DIR)/test_phx_vcn_gpuvm \
        $(TEST_BIN_DIR)/test_phx_vcn_userclient_transport \
        $(TEST_BIN_DIR)/test_phx_vcn_enc_session \
        $(TEST_BIN_DIR)/test_phx_vp9 \
        $(TEST_BIN_DIR)/test_phx_av1 \
        $(TEST_BIN_DIR)/test_phx_av1_vp9_hardening

VT_REAL_SRCS = src/vcn/phx_vcn_userclient_transport.cpp src/vcn/phx_vcn_zerocopy.cpp \
        src/vcn/phx_video_decoder.cpp \
        src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_parser.cpp \
        src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp \
        src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_parser.cpp \
        src/vcn/phx_vp9_probs.cpp \
        src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_parser.cpp \
        src/vcn/phx_av1_probs.cpp \
        src/vcn/phx_vcn_session.cpp

DARWIN_TESTS = $(TEST_BIN_DIR)/test_phx_vcn_vt_backend \
        $(TEST_BIN_DIR)/test_phx_vcn_vt_registration \
        $(TEST_BIN_DIR)/test_phx_vcn_vt_session \
        $(TEST_BIN_DIR)/test_phx_vcn_vt_real_pipeline \
        $(TEST_BIN_DIR)/test_phx_vcn_vt_enc_session \
        $(TEST_BIN_DIR)/test_vcn_iosurface_zerocopy

build:
	mkdir -p $@

$(TEST_BIN_DIR)/test_phx_vt_routing: tests/test_phx_vt_routing.cpp src/vcn/phx_vt_routing.cpp src/vcn/phx_vt_routing.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vt_routing.cpp src/vcn/phx_vt_routing.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_abi: tests/test_phx_vcn_abi.cpp src/phxbringup/PhxVcnABI.h src/phxbringup/PhxNativeABI.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_abi.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_userclient_transport: tests/test_phx_vcn_userclient_transport.cpp tests/phx_vcn_fake_kernel.h src/vcn/phx_vcn_userclient_transport.cpp src/vcn/phx_vcn_userclient_transport.h src/vcn/phx_vcn_coherent_arena.h src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vcn_ring_transport.h src/vcn/phx_vcn_session.h src/phxbringup/PhxVcnQueue.h src/phxbringup/PhxVcnABI.h src/phxbringup/PhxNativeABI.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_userclient_transport.cpp src/vcn/phx_vcn_userclient_transport.cpp src/vcn/phx_vcn_ring_transport.cpp -framework IOKit -framework CoreFoundation -o $@

$(TEST_BIN_DIR)/test_phx_vcn_gpuvm: tests/test_phx_vcn_gpuvm.cpp src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_coherent_arena.h src/phxbringup/PhxVcnABI.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_gpuvm.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_coherent_arena: tests/test_phx_vcn_coherent_arena.cpp src/vcn/phx_vcn_coherent_arena.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.cpp src/vcn/phx_h264_parser.h src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_coherent_arena.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_transport: tests/test_phx_vcn_transport.cpp src/vcn/phx_vcn_transport.cpp src/vcn/phx_vcn_transport.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_transport.cpp src/vcn/phx_vcn_transport.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vp9: tests/test_phx_vp9.cpp src/vcn/phx_vp9_parser.cpp src/vcn/phx_vp9_parser.h src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_vcn.h src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_decoder.h src/vcn/phx_vp9_probs.cpp src/vcn/phx_vp9_probs.h src/vcn/phx_av1_probs.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_bitstream.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vp9.cpp src/vcn/phx_vp9_parser.cpp src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp -o $@

$(TEST_BIN_DIR)/test_phx_av1: tests/test_phx_av1.cpp src/vcn/phx_av1_parser.cpp src/vcn/phx_av1_parser.h src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_vcn.h src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_decoder.h src/vcn/phx_av1_probs.cpp src/vcn/phx_av1_probs.h src/vcn/phx_vp9_probs.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_bitstream.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_av1.cpp src/vcn/phx_av1_parser.cpp src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp -o $@

$(TEST_BIN_DIR)/test_phx_av1_vp9_hardening: tests/test_phx_av1_vp9_hardening.cpp tests/fixtures/av1/av1_keyframes_1080p.inc tests/phx_vcn_fake_kernel.h src/vcn/phx_av1_parser.cpp src/vcn/phx_av1_parser.h src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_vcn.h src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_decoder.h src/vcn/phx_av1_probs.cpp src/vcn/phx_av1_probs.h src/vcn/phx_vp9_parser.cpp src/vcn/phx_vp9_parser.h src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_vcn.h src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_decoder.h src/vcn/phx_vp9_probs.cpp src/vcn/phx_vp9_probs.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vcn_userclient_transport.cpp src/vcn/phx_vcn_userclient_transport.h src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vcn_ring_transport.h src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_coherent_arena.h src/vcn/phx_vt_routing.cpp src/vcn/phx_vt_routing.h src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_bitstream.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_av1_vp9_hardening.cpp src/vcn/phx_av1_parser.cpp src/vcn/phx_av1_vcn.cpp src/vcn/phx_av1_decoder.cpp src/vcn/phx_av1_probs.cpp src/vcn/phx_vp9_parser.cpp src/vcn/phx_vp9_vcn.cpp src/vcn/phx_vp9_decoder.cpp src/vcn/phx_vp9_probs.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_userclient_transport.cpp src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vt_routing.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp -framework IOKit -framework CoreFoundation -o $@

$(TEST_BIN_DIR)/test_phx_vcn_enc_session: tests/test_phx_vcn_enc_session.cpp src/vcn/phx_vcn_enc_session.cpp src/vcn/phx_vcn_enc_session.h src/amd/phx_vcn_enc_msg.h src/vcn/phx_h264_parser.cpp src/vcn/phx_hevc_parser.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_enc_session.cpp src/vcn/phx_vcn_enc_session.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_hevc_parser.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_vt_backend: tests/test_phx_vcn_vt_backend.mm src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_vt_backend.h src/vcn/phx_vcn_coherent_arena.h src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_transport.cpp src/vcn/phx_vcn_transport.h src/vcn/phx_vt_routing.cpp src/vcn/phx_vt_routing.h $(VT_REAL_SRCS) | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -ObjC++ $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_vt_backend.mm src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp $(VT_REAL_SRCS) -framework CoreVideo -framework Foundation -framework IOKit -o $@

$(TEST_BIN_DIR)/test_phx_vcn_vt_registration: tests/test_phx_vcn_vt_registration.m src/nmplugin/phxvcnvt.m src/nmplugin/phxvcnvt.h src/nmplugin/phxvcnvt_decoder.mm src/nmplugin/phxvcnvt_spi.h src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_vt_backend.h src/vcn/phx_vcn_zerocopy.h src/vcn/phx_vcn_coherent_arena.h src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_transport.cpp src/vcn/phx_vcn_transport.h src/vcn/phx_vt_routing.cpp src/vcn/phx_vt_routing.h src/vcn/phx_h264_parser.cpp src/vcn/phx_h264_parser.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h $(VT_REAL_SRCS) | $(TEST_BIN_DIR)
	$(CXX) $(filter-out -std=%,$(CXXFLAGS)) -fobjc-arc -DPHXVCNVT_TEST_REGISTER $(INCLUDES) tests/test_phx_vcn_vt_registration.m src/nmplugin/phxvcnvt.m src/nmplugin/phxvcnvt_decoder.mm src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp $(VT_REAL_SRCS) -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework Foundation -framework IOSurface -framework IOKit -o $@

build/libphxvcnvt.dylib: src/nmplugin/phxvcnvt.m src/nmplugin/phxvcnvt.h src/nmplugin/phxvcnvt_decoder.mm src/nmplugin/phxvcnvt_encoder.mm src/nmplugin/phxvcnvt_spi.h src/nmplugin/build-phxvcnvt.sh src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_zerocopy.h src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_vcn_enc_session.cpp src/vcn/phx_vcn_enc_session.h src/amd/phx_vcn_enc_msg.h $(VT_REAL_SRCS) | build
	sh src/nmplugin/build-phxvcnvt.sh "$(abspath $@)"

build/libphxvcnvt-san.dylib: src/nmplugin/phxvcnvt.m src/nmplugin/phxvcnvt.h src/nmplugin/phxvcnvt_decoder.mm src/nmplugin/phxvcnvt_encoder.mm src/nmplugin/phxvcnvt_spi.h src/nmplugin/build-phxvcnvt.sh src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_zerocopy.h src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_vcn_enc_session.cpp src/vcn/phx_vcn_enc_session.h src/amd/phx_vcn_enc_msg.h $(VT_REAL_SRCS) | build
	PHXVCNVT_SAN_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=all" sh src/nmplugin/build-phxvcnvt.sh "$(abspath $@)"

$(TEST_BIN_DIR)/test_phx_vcn_vt_session: tests/test_phx_vcn_vt_session.mm src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_vt_backend.h src/vcn/phx_vcn_zerocopy.h src/vcn/phx_vcn_coherent_arena.h src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_transport.cpp src/vcn/phx_vcn_transport.h src/vcn/phx_vt_routing.cpp src/vcn/phx_vt_routing.h build/libphxvcnvt.dylib $(VT_REAL_SRCS) | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -ObjC++ $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_vt_session.mm src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp $(VT_REAL_SRCS) -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework Foundation -framework IOSurface -framework IOKit -o $@

$(TEST_BIN_DIR)/test_phx_vcn_vt_enc_session: tests/test_phx_vcn_vt_enc_session.mm src/amd/phx_vcn_enc_msg.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h build/libphxvcnvt.dylib | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -ObjC++ $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_vt_enc_session.mm src/vcn/phx_hevc_parser.cpp -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework Foundation -o $@

$(TEST_BIN_DIR)/test_phx_vcn_vt_real_pipeline: tests/test_phx_vcn_vt_real_pipeline.mm tests/fixtures/av1/av1_keyframes_1080p.inc tests/phx_vcn_fake_kernel.h src/nmplugin/phxvcnvt.m src/nmplugin/phxvcnvt.h src/nmplugin/phxvcnvt_decoder.mm src/nmplugin/phxvcnvt_encoder.mm src/nmplugin/phxvcnvt_spi.h src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_zerocopy.h src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_vcn_enc_session.cpp $(VT_REAL_SRCS) | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -ObjC++ $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_vt_real_pipeline.mm src/nmplugin/phxvcnvt.m src/nmplugin/phxvcnvt_decoder.mm src/nmplugin/phxvcnvt_encoder.mm src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp src/vcn/phx_vcn_enc_session.cpp $(VT_REAL_SRCS) -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework Foundation -framework IOSurface -framework IOKit -o $@

$(TEST_BIN_DIR)/test_vcn_iosurface_zerocopy: tests/test_vcn_iosurface_zerocopy.mm tests/fixtures/av1/av1_keyframes_4k.inc tests/fixtures/av1/av1_4k_8bit_3840x2160.ivf tests/fixtures/av1/av1_4k_10bit_3840x2160.ivf tests/phx_vcn_fake_kernel.h src/nmplugin/phxvcnvt.m src/nmplugin/phxvcnvt.h src/nmplugin/phxvcnvt_decoder.mm src/nmplugin/phxvcnvt_encoder.mm src/nmplugin/phxvcnvt_spi.h src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_vt_backend.h src/vcn/phx_vcn_zerocopy.h src/vcn/phx_vcn_zerocopy.cpp src/vcn/phx_vcn_gpuvm_budget.h src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp src/vcn/phx_vcn_enc_session.cpp $(VT_REAL_SRCS) | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -ObjC++ $(VCN_SAN) $(INCLUDES) tests/test_vcn_iosurface_zerocopy.mm src/nmplugin/phxvcnvt.m src/nmplugin/phxvcnvt_decoder.mm src/nmplugin/phxvcnvt_encoder.mm src/vcn/phx_vcn_vt_backend.mm src/vcn/phx_vcn_transport.cpp src/vcn/phx_vt_routing.cpp src/vcn/phx_vcn_enc_session.cpp $(VT_REAL_SRCS) -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework Foundation -framework IOSurface -framework IOKit -o $@

.PHONY: test-vcn test-vt test-vcn-iosurface-zerocopy
test-vcn-iosurface-zerocopy: $(TEST_BIN_DIR)/test_vcn_iosurface_zerocopy
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL -u PHX_VCN_ZEROCOPY_OUT ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_vcn_iosurface_zerocopy
test-vcn: $(VCN_TESTS)
	$(CXX) $(CXXFLAGS) -Wno-missing-field-initializers -fsanitize=address,undefined -fno-sanitize-recover=all -fno-exceptions -fno-rtti -Isrc/phxbringup/core/vcn tests/test_phx_vcn_embedded_fw.cpp src/phxbringup/core/vcn/phx_vcn_embedded_fw.cpp -lz -o $(TEST_BIN_DIR)/test_phx_vcn_embedded_fw
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_embedded_fw
	python3 -B tests/test_phx_vcn40_tool.py
	python3 -B tests/test_phx_vcndecode_tool.py
	@for t in $(VCN_TESTS); do \
		echo "Running $$t..."; \
		$$t || exit 1; \
	done

test-vt: $(DARWIN_TESTS) build/libphxvcnvt.dylib build/libphxvcnvt-san.dylib
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_backend
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL $(TEST_BIN_DIR)/test_phx_vcn_vt_registration
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_session --fail-closed build/libphxvcnvt.dylib
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_session build/libphxvcnvt.dylib
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_session build/libphxvcnvt-san.dylib
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_real_pipeline
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_enc_session build/libphxvcnvt.dylib
	nice -n 15 python3 -B tests/test_vcn_vt_late_registration.py
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL NVMTL_VCNVT=0 ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_enc_session build/libphxvcnvt.dylib --no-register-discovery
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL NVMTL_VCNVT=0 ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_enc_session build/libphxvcnvt.dylib --forced-fallback
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_enc_session build/libphxvcnvt-san.dylib
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL NVMTL_VCNVT=0 ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_phx_vcn_vt_enc_session build/libphxvcnvt-san.dylib --forced-fallback
	env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL -u PHX_VCN_ZEROCOPY_OUT ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_vcn_iosurface_zerocopy

# ---- Native Compute P3 + P8-2: Standalone GFX11 MEC Native Blit Engine (offline only) ----
$(TEST_BIN_DIR)/test_native_blit: tests/test_native_blit.c \
        src/nmplugin/nvmtl_pm4_gfx11_blit.h src/nmplugin/nvmtl_pm4_gfx11_blit.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_native_buf_coh.h src/nmplugin/nvmtl_native_vmid.h \
        src/nmplugin/nvmtl_compute_backend.h src/nmplugin/nvmtl_wave_size.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_pm4_gfx11_blit.c src/nmplugin/nvmtl_pm4_compute.c -o $@

$(TEST_BIN_DIR)/test_native_blit_engine: tests/test_native_blit_engine.c \
        src/nmplugin/nvmtl_native_blit.h src/nmplugin/nvmtl_native_blit.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_blit.c -lm -o $@

.PHONY: check-native-blit-compile test-native-blit
check-native-blit-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_pm4_gfx11_blit.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_blit.c
	@echo "check-native-blit-compile: OK (nvmtl_pm4_gfx11_blit.c + nvmtl_native_blit.c, C11 strict, no warnings, no link)"

test-native-blit: $(TEST_BIN_DIR)/test_native_blit $(TEST_BIN_DIR)/test_native_blit_engine
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_blit
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_blit_engine

# ---- Wave 12 W12-NM1 (Item 239): VMIDB_SHARED TAKEOVER hang-fix safety & contract suites ----
$(TEST_BIN_DIR)/test_wave12_nm1_blit_safety: tests/test_wave12_nm1_blit_safety.c \
        src/nmplugin/nvmtl_native_blit.h src/nmplugin/nvmtl_native_blit.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_blit.c -lm -o $@

.PHONY: test-wave12-nm1
test-wave12-nm1: $(TEST_BIN_DIR)/test_wave12_nm1_blit_safety
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave12_nm1_blit_safety
	python3 -B tests/test_wave12_nm1_bus_takeover_hang_fix.py
	@echo "test-wave12-nm1: OK (default CP-DMA-only blit safety, headless present window gate, success evidence fields)"

# ---- Wave 13 W13-NM2 (Item 244): windowed first-frame present attach classification ----
# Offline target runs only pure-CPU simulations (fake ObjC objects + injected
# queries, production classification logic reused from the shared header). The
# simulated binary links only libSystem/libobjc (+ sanitizer runtime), never
# AppKit/QuartzCore/CoreGraphics/Foundation/Metal or a real window. The original
# real-window AppKit test is isolated in the explicitly authorized manual entry
# below and is never built/run by test-wave13-nm2, NATIVE_METAL_ALL_TARGETS, or CI.
$(TEST_BIN_DIR)/test_wave13_nm2_window_attach.o: tests/test_wave13_nm2_window_attach.m \
        src/nmplugin/nvmtl_present_window_attach.h Makefile | $(TEST_BIN_DIR)
	xcrun clang -fno-objc-arc -O1 -g -Wall -Wextra -Werror -fblocks \
	    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
	    -c tests/test_wave13_nm2_window_attach.m -o $@

$(TEST_BIN_DIR)/test_wave13_nm2_window_attach: $(TEST_BIN_DIR)/test_wave13_nm2_window_attach.o \
        tests/test_wave13_nm2_window_attach.m src/nmplugin/nvmtl_present_window_attach.h Makefile | $(TEST_BIN_DIR)
	xcrun clang -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
	    $(TEST_BIN_DIR)/test_wave13_nm2_window_attach.o -lobjc -o $@

$(TEST_BIN_DIR)/test_wave13_nm2_window_attach_cli.o: tests/test_wave13_nm2_window_attach.m \
        src/nmplugin/nvmtl_present_window_attach.h Makefile | $(TEST_BIN_DIR)
	xcrun clang -fno-objc-arc -O1 -g -Wall -Wextra -Werror -fblocks \
	    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
	    -DW13_CLI_ONLY -c tests/test_wave13_nm2_window_attach.m -o $@

$(TEST_BIN_DIR)/test_wave13_nm2_window_attach_cli: $(TEST_BIN_DIR)/test_wave13_nm2_window_attach_cli.o \
        tests/test_wave13_nm2_window_attach.m src/nmplugin/nvmtl_present_window_attach.h Makefile | $(TEST_BIN_DIR)
	xcrun clang -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
	    $(TEST_BIN_DIR)/test_wave13_nm2_window_attach_cli.o -lobjc -o $@

# Explicitly authorized manual entry only: build-only targets, never built or
# executed by the default target, test-wave13-nm2, NATIVE_METAL_ALL_TARGETS, or
# CI. The pure-libSystem launcher refuses a missing/invalid token before it
# dlopens the adjacent AppKit/QuartzCore module; the real-window implementation
# is a module, not an internal executable payload.
$(TEST_BIN_DIR)/test_wave13_nm2_window_attach_manual: tests/test_wave13_nm2_window_attach_manual.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror tests/test_wave13_nm2_window_attach_manual.c -o $@

$(TEST_BIN_DIR)/test_wave13_nm2_window_attach_real_window.dylib: tests/test_wave13_nm2_window_attach_real_window.m \
        src/nmplugin/nvmtl_present_window_attach.h Makefile | $(TEST_BIN_DIR)
	xcrun clang -fobjc-arc -O1 -g -Wall -Wextra -Werror -fblocks -dynamiclib \
	    tests/test_wave13_nm2_window_attach_real_window.m \
	    -framework AppKit -framework QuartzCore -framework CoreGraphics -framework Foundation -o $@

.PHONY: test-wave13-nm2
test-wave13-nm2: $(TEST_BIN_DIR)/test_wave13_nm2_window_attach $(TEST_BIN_DIR)/test_wave13_nm2_window_attach_cli
	python3 -B tests/test_wave13_nm2_window_attach_fix.py --preflight-linkage ./$(TEST_BIN_DIR)/test_wave13_nm2_window_attach
	python3 -B tests/test_wave13_nm2_window_attach_fix.py --preflight-linkage ./$(TEST_BIN_DIR)/test_wave13_nm2_window_attach_cli
	ASAN_OPTIONS=detect_leaks=0 ./$(TEST_BIN_DIR)/test_wave13_nm2_window_attach
	ASAN_OPTIONS=detect_leaks=0 ./$(TEST_BIN_DIR)/test_wave13_nm2_window_attach_cli
	python3 -B tests/test_wave13_nm2_window_attach_fix.py
	@echo "test-wave13-nm2: OK (simulated pure-CPU windowed first-frame attach classification, injected queries, load-record guard, headless no-false-positive, background-thread safety)"

.PHONY: test-wave13-nm2-real-window-manual
test-wave13-nm2-real-window-manual: $(TEST_BIN_DIR)/test_wave13_nm2_window_attach_manual $(TEST_BIN_DIR)/test_wave13_nm2_window_attach_real_window.dylib
	@echo "test-wave13-nm2-real-window-manual: built only (NOT executed by make/CI); explicit authorized manual run requires --i-authorize-real-window-test on $(TEST_BIN_DIR)/test_wave13_nm2_window_attach_manual (libSystem-only launcher, dlopens adjacent test_wave13_nm2_window_attach_real_window.dylib)"

.PHONY: test-wave13-nm1
test-wave13-nm1: $(TEST_BIN_DIR)/test_native_render_g2_runtime
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_runtime
	python3 -B tests/test_wave13_nm1_g2_depth_stencil_deep_fix.py
	@echo "test-wave13-nm1: OK (G2 depth/stencil normal-render DB_RENDER_CONTROL, host plane clear, Mesa register parity)"

# ---- Wave 14 W14-NM2 (Item 250): multi-frame present/resize lifecycle, 4-stage bus E2E & structured telemetry ----
$(TEST_BIN_DIR)/test_wave14_nm2_present_telemetry: tests/test_wave14_nm2_present_telemetry.c \
        src/nmplugin/nvmtl_native_optin.h src/nmplugin/nvmtl_app_profile.h \
        src/nmplugin/nvmtl_native_telemetry.h src/nmplugin/nvmtl_native_telemetry.c \
        src/nmplugin/nvmtl_present_drawable_pool.h src/nmplugin/nvmtl_present_drawable_pool.c \
        src/nmplugin/nvmtl_native_present_iosurface.h src/nmplugin/nvmtl_native_present_iosurface.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_present_iosurface.c \
	    src/nmplugin/nvmtl_present_drawable_pool.c \
	    src/nmplugin/nvmtl_native_telemetry.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c -lpthread -o $@

$(TEST_BIN_DIR)/test_wave14_nm2_bus_e2e: tests/test_wave14_nm2_bus_e2e.c \
        src/nmplugin/nvmtl_native_metal_bus.h src/nmplugin/nvmtl_native_metal_bus.c \
        src/nmplugin/nvmtl_native_metal_bus_objc.h src/nmplugin/nvmtl_native_metal_bus_objc.c \
        src/nmplugin/nvmtl_native_core_runtime.h src/nmplugin/nvmtl_native_core_runtime.c \
        src/nmplugin/nvmtl_native_device.h src/nmplugin/nvmtl_native_device.c \
        src/nmplugin/nvmtl_native_cmdsched.c src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_native_scratch.c src/nmplugin/nvmtl_native_heap.c \
        src/nmplugin/nvmtl_native_sync.c src/nmplugin/nvmtl_native_blit.c \
        src/nmplugin/nvmtl_native_argbuf.c src/nmplugin/nvmtl_native_funcconst.c \
        src/nmplugin/nvmtl_native_render_multipass.c src/nmplugin/nvmtl_native_render_g2_runtime.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_native_render_g2.c src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.c src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.c src/nmplugin/nvmtl_native_render_shadow_diff.c \
        src/nmplugin/nvmtl_air_nir_loader.c src/nmplugin/nvmtl_air_nir_isa_cache.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.c src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_native_present_iosurface.c src/nmplugin/nvmtl_native_icb.c \
        src/nmplugin/nvmtl_native_query.c src/nmplugin/nvmtl_native_phx_transport.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL \
	    -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_metal_bus.c \
	    src/nmplugin/nvmtl_native_metal_bus_objc.c \
	    src/nmplugin/nvmtl_native_phx_transport.c \
	    src/nmplugin/nvmtl_native_core_runtime.c \
	    src/nmplugin/nvmtl_native_device.c \
	    src/nmplugin/nvmtl_native_cmdsched.c \
	    src/nmplugin/nvmtl_native_isa_cache.c \
	    src/nmplugin/nvmtl_native_scratch.c \
	    src/nmplugin/nvmtl_native_heap.c \
	    src/nmplugin/nvmtl_native_sync.c \
	    src/nmplugin/nvmtl_native_blit.c \
	    src/nmplugin/nvmtl_native_argbuf.c \
	    src/nmplugin/nvmtl_native_funcconst.c \
	    src/nmplugin/nvmtl_native_render_multipass.c \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_native_render_shadow_diff.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_air_nir_isa_cache.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_native_present_iosurface.c \
	    src/nmplugin/nvmtl_native_icb.c \
	    src/nmplugin/nvmtl_native_query.c -lm -lpthread -framework IOKit -framework CoreFoundation -o $@

.PHONY: test-wave14-nm2
test-wave14-nm2: $(TEST_BIN_DIR)/test_wave14_nm2_present_telemetry $(TEST_BIN_DIR)/test_wave14_nm2_bus_e2e
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave14_nm2_present_telemetry
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave14_nm2_bus_e2e
	python3 -B tests/test_wave14_nm2_multiframe_present_e2e.py
	@echo "test-wave14-nm2: OK (100-frame+resize present pool, 4-stage bus E2E ordering, per-app opt-in guard, structured telemetry)"

# ---- Wave 14E (Item 259): shader ISA pool dedup/reuse & process-exit SurfaceShare release closure ----
.PHONY: test-wave14e
test-wave14e: $(TEST_BIN_DIR)/test_native_compute_backend $(TEST_BIN_DIR)/test_surf_share_lifecycle
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_compute_backend
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_surf_share_lifecycle
	python3 -B tests/test_wave14e_shader_pool_and_surfshare_exit.py
	@echo "test-wave14e: OK (shader ISA dedup/reuse + 256-slot pool, process-exit SurfaceShare release closure, Case B 6/6 readback)"

# ---- Wave 14 W14-NM1 (Item 249): G2 4x MSAA resolve, formats+Depth16, indexed/instanced, same-CB RTT ----
.PHONY: test-wave14-nm1
test-wave14-nm1: $(TEST_BIN_DIR)/test_native_render_g2_runtime $(TEST_BIN_DIR)/test_native_render_g2 $(TEST_BIN_DIR)/test_native_render_multipass $(TEST_BIN_DIR)/test_native_render_g2_probe
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_runtime
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_multipass
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_probe
	python3 -B tests/test_metal_native_render_g2_probe.py
	python3 -B tests/test_wave14_nm1_g2_msaa_formats_indexed_rtt.py
	@echo "test-wave14-nm1: OK (G2 native 4x MSAA resolve, formats+Depth16, indexed/instanced draws, same-CB RTT)"

# ---- Wave 15 W15-NM1 (Item 262): same-CB multi-pass G2 RTT closure (default-on under NVMTL_RENDER_G2=1) ----
W15_REAL_DYLIB := /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib
.PHONY: test-wave15-nm1
test-wave15-nm1: $(TEST_BIN_DIR)/test_native_render_g2_runtime $(TEST_BIN_DIR)/test_native_render_g2 $(TEST_BIN_DIR)/test_native_render_multipass $(TEST_BIN_DIR)/test_native_render_g2_probe
	@d="$(W15_REAL_DYLIB)"; \
	if [ -r "$$d" ]; then \
	    NVMTL_G2_TEST_DYLIB="$$d" ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_runtime; \
	else \
	    ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_runtime; \
	fi
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_multipass
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_probe
	python3 -B tests/test_metal_native_render_g2_probe.py
	python3 -B tests/test_wave15_nm1_g2_multipass_rtt.py
	@echo "test-wave15-nm1: OK (same-CB multi-pass G2 RTT default-on under NVMTL_RENDER_G2=1, kill switch, 3-pass chain, fail-closed MSAA whole CB, shadow-diff span safety, real-dylib G2 bridge)"

# ---- Wave 15 W15-NM2 (Item 263): G2 real-app dynamic states, full blend, multi-texture/sampler & probe ----
$(TEST_BIN_DIR)/test_wave15_nm2_g2_realapp: tests/test_wave15_nm2_g2_realapp.c \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c -lm -o $@

WAVE15_REALAPP_PROBE := build/tools/metal_native_realapp_e2e_probe
$(WAVE15_REALAPP_PROBE): tools/metal_native_realapp_e2e_probe.m Makefile
	mkdir -p build/tools
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation $< -o $@
	codesign --force --sign - $@

WAVE15_REAL_DYLIB := /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib

.PHONY: test-wave15-nm2
test-wave15-nm2: $(TEST_BIN_DIR)/test_wave15_nm2_g2_realapp $(TEST_BIN_DIR)/test_native_render_g2_runtime \
                 $(TEST_BIN_DIR)/test_native_render_g2 $(WAVE15_REALAPP_PROBE)
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave15_nm2_g2_realapp
	ASAN_OPTIONS=detect_leaks=0 NVMTL_G2_TEST_DYLIB=$(WAVE15_REAL_DYLIB) $(TEST_BIN_DIR)/test_native_render_g2_runtime
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2
	$(WAVE15_REALAPP_PROBE) --self-test
	$(WAVE15_REALAPP_PROBE) --validate-source
	$(WAVE15_REALAPP_PROBE) --dry-run
	python3 -B tests/test_wave15_nm2_realapp_probe.py
	@echo "test-wave15-nm2: OK (G2 exhaustive blend matrix, dynamic per-draw states, multi-texture/sampler, real-dylib bridge 0 failed, real-app probe offline gpu_calls=0)"

# ---- Wave 15C (Item 264): G2 color-clear reference ISA s_code_end registration + real-app full-chain audit ----
.PHONY: test-wave15c
test-wave15c: $(TEST_BIN_DIR)/test_native_compute_backend $(TEST_BIN_DIR)/test_native_render_g2_runtime \
              $(TEST_BIN_DIR)/test_native_render_g2 $(WAVE15_REALAPP_PROBE)
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_compute_backend
	ASAN_OPTIONS=detect_leaks=0 NVMTL_G2_TEST_DYLIB=$(WAVE15_REAL_DYLIB) $(TEST_BIN_DIR)/test_native_render_g2_runtime
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2
	python3 -B tests/test_wave14e_shader_pool_and_surfshare_exit.py
	$(WAVE15_REALAPP_PROBE) --self-test
	$(WAVE15_REALAPP_PROBE) --validate-source
	$(WAVE15_REALAPP_PROBE) --dry-run
	python3 -B tests/test_wave15_nm2_realapp_probe.py
	@echo "test-wave15c: OK (register_shader accepts GFX11 s_code_end prefetch pad + uploads full ISA; real register_shader + real dylib + MTLLoadActionClear over all 5 real-app scenes; Metal viewport YSCALE=-h/2; offline probe gpu_calls=0)"

# ---- Wave 16 W16-NM2 (Item 266): G2 draw/pipeline/format/clear/T# coverage (1024-entry shader pool, MRT3/4, clears) ----
$(TEST_BIN_DIR)/test_wave16_nm2_g2_core: tests/test_wave16_nm2_g2_core.c \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c -lm -o $@

$(TEST_BIN_DIR)/test_wave16_nm2_g2_async_pool: tests/test_wave16_nm2_g2_async_pool.c \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_async.c \
	    src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_native_runtime.c -lpthread -lm -o $@

.PHONY: test-wave16-nm2
test-wave16-nm2: $(TEST_BIN_DIR)/test_wave16_nm2_g2_core $(TEST_BIN_DIR)/test_wave16_nm2_g2_async_pool
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave16_nm2_g2_core
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave16_nm2_g2_async_pool
	python3 -B tests/test_wave16_nm2_g2_contract.py
	@echo "test-wave16-nm2: OK (G2 clear/format/MRT3-4/T# breadth/vertex formats, 1024-entry shader pool + LRU eviction, I-1/I-2/I-3)"

# ---- Wave 16 W16-NM3 (Item 266): real-app opt-in telemetry, 13-bucket histogram, coherency & probes ----
.PHONY: test-wave16-nm3
test-wave16-nm3:
	python3 -B tests/test_wave16_nm3_telemetry.py
	python3 -B tests/test_wave16_nm3_coherency.py
	python3 -B tests/test_wave16_nm3_mixed_cb.py
	python3 -B tests/test_wave16_nm3_probes.py
	@echo "test-wave16-nm3: OK (real-app opt-in telemetry, 13-bucket histogram, mixed-CB exact masks, coherency, offline probes gpu_calls=0)"

# ---- Wave 17 W17-NM1 (Item 269): mixed Render G2 -> MEC blit chain, color backing align, coherency recovery ----
$(TEST_BIN_DIR)/test_wave17_nm1_core: tests/test_wave17_nm1_core.c \
        src/nmplugin/nvmtl_native_driver.h src/nmplugin/nvmtl_native_buf_coh.h \
        src/nmplugin/nvmtl_pm4_gfx11_blit.h src/nmplugin/nvmtl_pm4_gfx11_blit.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_pm4_gfx11_blit.c src/nmplugin/nvmtl_pm4_compute.c -lm -o $@

$(TEST_BIN_DIR)/test_wave17_nm1_async_chain: tests/test_wave17_nm1_async_chain.c \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_async.c src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_native_runtime.c -lpthread -lm -o $@

.PHONY: test-wave17-nm1
test-wave17-nm1: $(TEST_BIN_DIR)/test_wave17_nm1_core $(TEST_BIN_DIR)/test_wave17_nm1_async_chain
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave17_nm1_core
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave17_nm1_async_chain
	python3 -B tests/test_wave17_nm1_wiring.py
	python3 -B tests/test_wave17_nm1_probes.py
	@echo "test-wave17-nm1: OK (I-ALIGN allocator, mixed Render->Blit whole-CB chain, overwrite-aware coherency recovery, real-app probes gpu_calls=0)"

# ---- Wave 17 W17-NM2 (Item 269): 8 fragment T#/S# coverage, additive capture diagnostics & 10-scene probe ----
$(TEST_BIN_DIR)/test_wave17_nm2_g2_coverage: tests/test_wave17_nm2_g2_coverage.c \
        src/nmplugin/nvmtl_native_render_g2_runtime.c src/nmplugin/nvmtl_native_render_g2.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.c src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.c src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.c src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.c src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_native_runtime.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c src/nmplugin/nvmtl_native_render_g2.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_native_async.c \
	    src/nmplugin/nvmtl_native_runtime.c -lm -o $@

.PHONY: test-wave17-nm2
test-wave17-nm2: $(TEST_BIN_DIR)/test_wave17_nm2_g2_coverage
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave17_nm2_g2_coverage
	python3 -B tests/test_wave17_nm2_g2_coverage.py
	@echo "test-wave17-nm2: OK (8+8 fragment T#/S#, 512B Set-0 table, additive capture diagnostics, 10-scene coverage probe gpu_calls=0)"

# ---- Wave 17 integration (Item 269): cross-track wiring (compare sampler, explicit-format T#, 2D-array, replaceRegion) ----
.PHONY: test-wave17-integration check-wave17
test-wave17-integration:
	python3 -B tests/test_wave17_integration_wiring.py
	@echo "test-wave17-integration: OK (compare sampler forwarding, explicit-format T# + 2D-array opt-in admission/default fail-closed, 8-texture loop, replaceRegion _g2NativeBuf upload)"

check-wave17: test-wave17-nm1 test-wave17-nm2 test-wave17-integration
	@echo "check-wave17: OK (Wave 17 NM1 + NM2 + integration cross-track wiring; strictly offline)"

# ---- Wave 18A integration (Item 270): G2 point-sprite/vfmt, FC hand-off, SW_64KB_Z_X tiled-depth seam ----
$(TEST_BIN_DIR)/test_wave18a_tiled_depth_tex: tests/test_wave18a_tiled_depth_tex.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c -lm -o $@

.PHONY: test-wave18a-tiled-depth-tex test-wave18a check-wave18a
test-wave18a-tiled-depth-tex: $(TEST_BIN_DIR)/test_wave18a_tiled_depth_tex
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave18a_tiled_depth_tex
	@echo "test-wave18a-tiled-depth-tex: OK (GFX11 SW_64KB_Z_X tiled-depth T# encoder + G1 fail-closed seam, 0 GPU submissions)"

test-wave18a: test-wave18a-tiled-depth-tex test-native-render-g2 test-native-render-g2-runtime test-native-render-g1-runtime $(TEST_BIN_DIR)/test_wave16_nm2_g2_core
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave16_nm2_g2_core
	python3 -B tests/test_wave10_air_nir_multibuf_fc.py
	python3 -B tests/test_stage3_phase18_graphics.py
	@echo "test-wave18a: OK (W18A-1 point-sprite/vfmt, W18A-2 FC hand-off, W18A-3/4 tiled-depth seam; strictly offline)"

check-wave18a: test-wave18a test-native-render-g1-plan
	@echo "check-wave18a: OK (Wave 18A cross-track integration + full offline suites; strictly offline)"

# ---- Wave 18B integration (Item 272): clear-prefix closure, SceneKit breadth, FC hardening & cross-track seams ----
# Offline cross-track harness linking the combined Track A/B/C runtime + multipass + G2 emitter path.
$(TEST_BIN_DIR)/test_wave18b_integration_cross_track: tests/test_wave18b_integration_cross_track.c \
        src/nmplugin/nvmtl_native_render_multipass.h src/nmplugin/nvmtl_native_render_multipass.c \
        src/nmplugin/nvmtl_native_render_g2_runtime.h src/nmplugin/nvmtl_native_render_g2_runtime.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.h src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.h src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_native_render_shadow_diff.h src/nmplugin/nvmtl_native_render_shadow_diff.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_multipass.c \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_native_render_shadow_diff.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c -lm -o $@

.PHONY: test-wave18b-multipass test-wave18b-scenekit test-wave18b-fc test-wave18b-integration test-wave18b check-wave18b
test-wave18b-multipass:
	python3 -B tests/test_wave18b_multipass_clear.py
	@echo "test-wave18b-multipass: OK (W18B-NM1 G0 clear-prefix closure, per-draw Set-0 table VA & MP refusal log contracts; strictly offline)"

test-wave18b-scenekit:
	python3 -B tests/test_wave18b_scenekit_contract.py
	@echo "test-wave18b-scenekit: OK (W18B-NM2 sparse buffer remap, per-draw texture tables & refusal diagnostics contracts; strictly offline)"

test-wave18b-fc: $(TEST_BIN_DIR)/test_air_nir_loader
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_air_nir_loader
	python3 -B tests/test_wave18b_fc_hardening.py
	@echo "test-wave18b-fc: OK (W18B-NM3 FC graduation hardening, G1/G2 gate parity & offline FC matrix; strictly offline)"

test-wave18b-integration: $(TEST_BIN_DIR)/test_wave18b_integration_cross_track
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave18b_integration_cross_track
	python3 -B tests/test_wave18b_integration_cross_track.py
	@echo "test-wave18b-integration: OK (combined runtime+multipass+G2 clear-prefix, per-draw Set-0 table VA, pipeline switch, mp-refuse attribution & FC parity; strictly offline)"

test-wave18b: test-wave18b-multipass test-wave18b-scenekit test-wave18b-fc test-wave18b-integration
	@echo "test-wave18b: OK (all Wave 18B track + cross-track offline suites; strictly offline)"

check-wave18b: test-wave18b-integration test-native-render-g2 test-native-render-g2-runtime test-native-render-multipass test-wave17-nm2 test-wave16-nm3
	@echo "check-wave18b: OK (Wave 18B cross-track integration + full offline suites; strictly offline)"

# ---- Wave 18C integration (Item 273): compile-fc graduation, G2 1x BARYC/views, 1D coherency & cross-track seams ----
# Offline coherency state-machine suite (pure-C header policy; no extra TUs).
$(TEST_BIN_DIR)/test_wave18c_coherency: tests/test_wave18c_coherency.c \
        src/nmplugin/nvmtl_native_driver.h src/nmplugin/nvmtl_native_buf_coh.h \
        src/nmplugin/nvmtl_gfx11_spi_baryc.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< -o $@

# Offline Wave 18C cross-track harness (NM1 compiled shader metadata -> NM2 runtime/T# -> NM3 coherency).
$(TEST_BIN_DIR)/test_wave18c_integration_cross_track: tests/test_wave18c_integration_cross_track.c \
        src/nmplugin/nvmtl_native_render_multipass.h src/nmplugin/nvmtl_native_render_multipass.c \
        src/nmplugin/nvmtl_native_render_g2_runtime.h src/nmplugin/nvmtl_native_render_g2_runtime.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_g2_private_mirror.h \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.h src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.h src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_native_render_shadow_diff.h src/nmplugin/nvmtl_native_render_shadow_diff.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_air_nir_gfx_layout.h src/nmplugin/nvmtl_air_nir_gfx_layout.c \
        src/nmplugin/nvmtl_gfx11_spi_baryc.h \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	tmp="$@.tmp.$$$$"; \
	trap 'rm -rf "$$tmp" "$$tmp.dSYM"' EXIT HUP INT TERM; \
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_multipass.c \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_native_render_shadow_diff.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c -lm -o "$$tmp" && \
	mv -f "$$tmp" "$@" && rm -rf "$$tmp.dSYM" && trap - EXIT HUP INT TERM

.PHONY: test-wave18c-nm1 test-wave18c-nm2 test-wave18c-nm3 test-wave18c-integration test-wave18c check-wave18c
test-wave18c-nm1: $(TEST_BIN_DIR)/test_air_nir_loader
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_air_nir_loader
	python3 -B tests/test_wave18c_scenekit_compile.py
	python3 -B tests/test_wave18c_fc_graduation.py
	@echo "test-wave18c-nm1: OK (W18C-NM1 shared 1x SPI_BARYC whitelist, live-arg texture scan & FC default-ON graduation; strictly offline)"

test-wave18c-nm2: $(TEST_BIN_DIR)/test_native_render_g2 $(TEST_BIN_DIR)/test_native_render_g2_runtime
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_runtime
	python3 -B tests/test_wave18c_g2_baryc_views.py
	python3 -B tests/test_wave18c_g2_tex_diag.py
	@echo "test-wave18c-nm2: OK (W18C-NM2 G2/G1 1x SPI_BARYC whitelist, texture-view fail-closed guard, 2DArray upload & T# diagnostics; strictly offline)"

test-wave18c-nm3: $(TEST_BIN_DIR)/test_wave18c_coherency $(TEST_BIN_DIR)/test_native_render_multipass \
		$(TEST_BIN_DIR)/test_wave18b_integration_cross_track
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave18c_coherency
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_multipass
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave18b_integration_cross_track
	python3 -B tests/test_wave18c_diag_contract.py
	python3 -B tests/test_wave18c_m2_shadow_diff_desync.py
	python3 -B tests/test_wave18b_multipass_clear.py
	python3 -B tests/test_wave18b_integration_cross_track.py
	@echo "test-wave18c-nm3: OK (W18C-NM3 clean native release, RADV read/write classification, full-plane desync clear, Item 277 M2 shadow-diff desync model & multipass mp-refuse; strictly offline)"

test-wave18c-integration: $(TEST_BIN_DIR)/test_wave18c_integration_cross_track
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave18c_integration_cross_track
	python3 -B tests/test_wave18c_integration_cross_track.py
	python3 -B tests/test_wave18c_followup_contract.py
	@echo "test-wave18c-integration: OK (NM1/NM2/NM3 seam wiring, BARYC agreement, T# 2DArray, coherency lifecycle, unused-buffer BDA/shadow-diff follow-up, FC/MSAA invariants; strictly offline)"

test-wave18c: test-wave18c-nm1 test-wave18c-nm2 test-wave18c-nm3 test-wave18c-integration
	@echo "test-wave18c: OK (all Wave 18C track + cross-track offline suites; strictly offline)"

check-wave18c: test-wave18c-integration test-native-render-g2 test-native-render-g2-runtime test-native-render-multipass test-wave17-nm2 test-wave16-nm3 test-item275-g2-private-buffer test-item283-private-bytes-guard test-item282-nullcb-guard test-item291-scenekit-pixel-diff test-item292-scenekit-texture-blockers test-item293-unused-texture-liveness test-item294-binding-capture-diag test-item295-ibo-binding-capture test-item296-next-scenekit-blocker test-item297-g2-probe-timeout test-item298-scenekit-synthetic-cases test-item302-native-g2-dependency-stage1 test-item303-air-decode-bitstream test-item303-air-decode-semantic test-item309-g2-stage3b test-item315-g2-stage3c
	@echo "check-wave18c: OK (Wave 18C cross-track integration + full offline suites; strictly offline)"

# ---- Item 291: SceneKit 1x snapshot PNG export + CPU-only deterministic RADV-control pixel diff (offline only) ----
.PHONY: test-item291-scenekit-pixel-diff
test-item291-scenekit-pixel-diff:
	python3 -B tests/test_item291_scenekit_pixel_diff.py
	@echo "test-item291-scenekit-pixel-diff: OK (SceneKit 1x PNG export live-only, offline gpu_calls=0; deterministic pixel diff exact/within/over tolerance, dimensions/format/malformed; strictly offline)"

# ---- Item 292: SceneKit commonprofile sampled-texture blocker (deferred unused-slot pruning, offline only) ----
.PHONY: test-item292-scenekit-texture-blockers
test-item292-scenekit-texture-blockers:
	python3 -B tests/test_item292_scenekit_texture_blockers.py
	@echo "test-item292-scenekit-texture-blockers: OK (deferred unused sampled-texture pruning, live-slot fail-closed shape gate, frozen gates/invariants; C model tests run in test-native-render-g2-runtime; strictly offline)"

# ---- Item 293: unused sampled-texture native-buffer commit & surface liveness (offline only) ----
.PHONY: test-item293-unused-texture-liveness
test-item293-unused-texture-liveness:
	python3 -B tests/test_item293_unused_texture_commit_liveness.py
	@echo "test-item293-unused-texture-liveness: OK (unused sampled-texture commit/surface liveness exclusion, live/unknown fail-closed; C model tests run in test-native-render-g2-runtime; strictly offline)"

# ---- Item 294: capture-only bounded NVMTL_RENDER_G2_LOG VS/PS buffer-binding diagnostic (offline only) ----
.PHONY: test-item294-binding-capture-diag
test-item294-binding-capture-diag:
	python3 -B tests/test_item294_binding_capture_diag.py
	@echo "test-item294-binding-capture-diag: OK (bounded capture-only VS/PS binding diagnostic, live/unused/undeclared/missing/malformed fail-closed, no raw VA/pointer, frozen gates; C model tests run in test-native-render-g2-runtime; strictly offline)"

# ---- Item 295: bounded indexed-draw IBO binding rows in the capture-only binding diagnostic (offline only) ----
.PHONY: test-item295-ibo-binding-capture
test-item295-ibo-binding-capture:
	python3 -B tests/test_item295_ibo_binding_capture_diag.py
	@echo "test-item295-ibo-binding-capture: OK (additive bounded indexed-draw IBO diagnostic row, exact gate and 64-line bound, unknown/indirect fail-closed, read-only; C model tests run in test-native-render-g2-runtime; strictly offline)"

# ---- Item 296: post-Item-295 SceneKit 1x blocker audit and staged capture-only plan (offline only) ----
.PHONY: test-item296-next-scenekit-blocker
test-item296-next-scenekit-blocker:
	python3 -B tests/test_item296_next_scenekit_blocker_audit.py
	@echo "test-item296-next-scenekit-blocker: OK (SceneKit-shaped complete VS/PS/IBO rows, synthetic probe 1B-1E gap, frozen gates/4x MSAA/kKextBuild=36; C model tests run in test-native-render-g2-runtime; strictly offline)"

# ---- Item 297: bounded fail-closed timeout for the native-render G2 Metal probe (offline only) ----
.PHONY: test-item297-g2-probe-timeout
test-item297-g2-probe-timeout:
	python3 -B tests/test_item297_g2_probe_timeout.py
	python3 -B tests/test_metal_native_render_g2_probe.py
	@echo "test-item297-g2-probe-timeout: OK (bounded --timeout-ms wait, fail-closed exit 5 timeout abort, offline refusal/gates unchanged, CPU-only self-test; strictly offline)"

# ---- Item 298: CPU-only synthetic SceneKit 1x cases 1B-1E (offline only; synthetic model values) ----
.PHONY: test-item298-scenekit-synthetic-cases
test-item298-scenekit-synthetic-cases:
	python3 -B tests/test_item298_scenekit_synthetic_cases.py
	@echo "test-item298-scenekit-synthetic-cases: OK (CPU-only synthetic SceneKit 1x 1A-1E model coverage, Private/Managed offsets/gates, indexed IBO rows, 2DArray layer, fail-closed 4x MSAA, frozen gates; C model tests run in test-native-render-g2-runtime; strictly offline)"

# Item 303: original pure-C LLVM-free AIR bitcode container/wrapper + record traversal
# boundary (no semantic AIR decode, no text output, no runtime wiring).
$(TEST_BIN_DIR)/nvmtl_air_decode.o: src/nmplugin/nvmtl_air_decode.c src/nmplugin/nvmtl_air_decode.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -Isrc/nmplugin -c $< -o $@

$(TEST_BIN_DIR)/test_air_decode_bitstream: tests/test_air_decode_bitstream.c \
        src/nmplugin/nvmtl_air_decode.c src/nmplugin/nvmtl_air_decode.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_air_decode.c -o $@

.PHONY: test-item303-air-decode-bitstream
test-item303-air-decode-bitstream: $(TEST_BIN_DIR)/test_air_decode_bitstream $(TEST_BIN_DIR)/nvmtl_air_decode.o
	ASAN_OPTIONS=detect_leaks=0 ./$(TEST_BIN_DIR)/test_air_decode_bitstream
	python3 -B tests/test_item303_air_decode_boundary.py
	@echo "test-item303-air-decode-bitstream: OK (original pure-C AIR container/wrapper + bitstream record traversal, structured fail-closed unsupported-record rejection, bounded malformed/truncated/oversize fixtures, static symbol audit, gate unwired/defaults unchanged; strictly offline)"

# ---- Item 302 stage 1 (Item 301 PR1): default-OFF standalone gate contract + dependency audit (offline only, no runtime wiring) ----
$(TEST_BIN_DIR)/test_air_decode_semantic: tests/test_air_decode_semantic.c \
        src/nmplugin/nvmtl_air_decode.c src/nmplugin/nvmtl_air_decode.h | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_air_decode.c -o $@

.PHONY: test-item303-air-decode-semantic
test-item303-air-decode-semantic: $(TEST_BIN_DIR)/test_air_decode_semantic $(TEST_BIN_DIR)/nvmtl_air_decode.o
	ASAN_OPTIONS=detect_leaks=0 ./$(TEST_BIN_DIR)/test_air_decode_semantic
	python3 -B tests/test_item303_semantic_audit.py
	@echo "test-item303-air-decode-semantic: OK (2C minimal version-2 checked semantic IR subset, hand-authored binary fixtures, invalid-reference/unknown-record/limit/malformed/matrix-unroll refusal, static symbol audit; gate unwired/defaults/cache unchanged; strictly offline)"

# Item 316: opt-in real f32/vector constant-return graphics semantic decode in the
# original C AIR decoder (flags=FLOAT_VECTOR), text -> real AIR frontend when Mesa is provided.
.PHONY: test-item316-air-real-decode
test-item316-air-real-decode:
	nice -n 15 python3 -B tests/test_item316_air_real_decode.py
	@echo "test-item316-air-real-decode: OK (Item 316 real f32/vector VS/PS constant semantic decode, hand-authored bitcode fixtures, canonical text, metadata/bindings/ABI/ISA checks, optional real libnullarc_air_nir CPU frontend; decoder unwired, activation/gate/cache unchanged; strictly offline)"

.PHONY: test-item302-native-g2-dependency-stage1
test-item302-native-g2-dependency-stage1:
	python3 -B tools/audit_native_g2_dependencies.py --self-test
	python3 -B tools/audit_native_g2_dependencies.py
	python3 -B tests/test_item302_native_g2_dependency_stage1.py
	@echo "test-item302-native-g2-dependency-stage1: OK (NVMTL_RENDER_G2_STANDALONE exact-'1' default-OFF unwired contract, critical-process refusal, known RADV/translator/libLLVM anchors, standalone core source/build audit; C model tests run in test-native-render-g2-runtime; strictly offline)"

# ---- Item 308: no-copy fallback ownership/lifetime review + deterministic CPU mock deallocator/sync tests (offline only) ----
.PHONY: test-item308-buffer-lifetime
test-item308-buffer-lifetime:
	python3 -B tests/test_item308_buffer_lifetime.py
	@echo "test-item308-buffer-lifetime: OK (no-copy fallback deallocator ownership capture/retire order, CPU mock lifetime/sync cases; strictly offline)"

# ---- Item 309 stage 3B: production G2 runtime adapter into shape/backend-ops boundary (offline only, unwired) ----
.PHONY: test-item309-g2-stage3b
test-item309-g2-stage3b:
	python3 -B tests/test_item309_g2_stage3b.py
	@echo "test-item309-g2-stage3b: OK (production adapter from real captured descriptor/AIR producer structs, differential parity vs G2 classifier/emitter/runtime CPU path, missing-metadata/4x zero-callback rejects, isolated symbols, default/standalone gates unchanged; strictly offline)"

# ---- Item 315 stage 3C: production G2 runtime preflight + draw/pass shape integration (offline only) ----
.PHONY: test-item315-g2-stage3c
test-item315-g2-stage3c:
	python3 -B tests/test_item315_g2_stage3c.py
	@echo "test-item315-g2-stage3c: OK (production capture -> adapter commit per draw -> shape-driven pass/draw construction/eligibility, contextual shape->FB rejection masks, packet parity vs committed-shape reference, plugin/test build wiring, scoped audits; strictly offline)"

# ---- Item 275: G2 Private buffer mirror policy (A-authoritative, one-way A->B, offline only) ----
$(TEST_BIN_DIR)/test_g2_private_mirror: tests/test_g2_private_mirror.c \
        src/nmplugin/nvmtl_g2_private_mirror.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< -o $@

.PHONY: test-item275-g2-private-buffer
test-item275-g2-private-buffer: $(TEST_BIN_DIR)/test_g2_private_mirror
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_g2_private_mirror
	python3 -B tests/test_item275_private_buffer_g2_contract.py
	@echo "test-item275-g2-private-buffer: OK (Item 275 A-authoritative Private G2 mirror: one-way A->B refresh, fence visibility, native writes refused, sticky rejects; strictly offline)"

# ---- Item 283: Private newBufferWithBytes fail-closed native-backing guard (offline only) ----
# ---- Item 287: ordered Managed G2 VMID-B snapshot mirror (offline only) ----
$(TEST_BIN_DIR)/test_g2_managed_mirror: tests/test_g2_managed_mirror.c \
        src/nmplugin/nvmtl_g2_managed_mirror.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< -o $@

.PHONY: test-item287-managed-g2
test-item287-managed-g2: $(TEST_BIN_DIR)/test_g2_managed_mirror
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_g2_managed_mirror
	python3 -B tests/test_item287_managed_g2_contract.py
	@echo "test-item287-managed-g2: OK (Item 287 ordered Managed G2 VMID-B snapshot mirror: exclusive shadow->B snapshot, fence ordering, RADV/native ownership, sticky DESYNC, native writes refused; strictly offline)"

# ---- Item 283: Private newBufferWithBytes fail-closed native-backing guard (offline only) ----
.PHONY: test-item283-private-bytes-guard
test-item283-private-bytes-guard:
	python3 -B tests/test_item283_private_bytes_guard.py
	@echo "test-item283-private-bytes-guard: OK (Item 283 Private newBufferWithBytes never gains a Shared/P3/G2 native backing; Shared/Managed preserved; strictly offline)"

# ---- Item 282: NULL synthetic error command-buffer guard (offline only) ----
$(TEST_BIN_DIR)/test_item282_nullcb_guard: tests/test_item282_nullcb_guard.c \
        src/nmplugin/nvmtl_cmd_cb_guard.h src/nmplugin/nvmtl_completion.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< -o $@

.PHONY: test-item282-nullcb-guard
test-item282-nullcb-guard: $(TEST_BIN_DIR)/test_item282_nullcb_guard
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_item282_nullcb_guard
	python3 -B tests/test_item282_nullcb_guard.py
	@echo "test-item282-nullcb-guard: OK (Item 282 synthetic error CB NULL guard: render/compute/blit/pass RADV entry points fail closed, healthy recording unchanged, error propagation retained; strictly offline)"

# P3B: standalone Metal E2E blit harness (compile-only; NEVER run against live GPU without owner approval)
NATIVE_BLIT_E2E := build/tools/native_blit_metal_e2e
$(NATIVE_BLIT_E2E): tools/native_blit_metal_e2e.m \
        src/nmplugin/nvmtl_pm4_gfx11_blit.h src/nmplugin/nvmtl_compute_backend.h \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_native_buf_coh.h \
        src/nmplugin/nvmtl_native_vmid.h Makefile
	mkdir -p build/tools
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -Isrc/nmplugin $< \
	    -framework Metal -framework Foundation -o $@

.PHONY: native-blit-metal-e2e-build
native-blit-metal-e2e-build: $(NATIVE_BLIT_E2E)
	@echo "native-blit-metal-e2e-build: OK ($(NATIVE_BLIT_E2E), build only, not executed)"
# ---- End Native Compute P3 ----

# ---- Native Render G0 Prototype (Items 116 / 118): standalone GFX11 IP_GFX offscreen PM4 encoder & probe ----
# Offline unit tests & --dry-run make ZERO IOKit calls, ZERO GPU submissions, and ZERO WindowServer touches.
# The standalone probe binary links nvmtl_pm4_phxn_c.c + IOKit solely for its explicitly gated
# `--live --i-understand-live-gpu` Stage G0B execution path (never invoked by `make test-native-render-g0`).
$(TEST_BIN_DIR)/test_native_render_g0: tests/test_native_render_g0.c tools/native_render_g0_probe.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_pm4_gfx11_render.c -lm -o $@

build/native_render_g0_probe: tools/native_render_g0_probe.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_phxn_c.h src/nmplugin/nvmtl_pm4_phxn_c.c \
        src/nmplugin/nvmtl_pm4_compute.h src/phxbringup/PhxNativeABI.h Makefile | build
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -Isrc/nmplugin \
	    tools/native_render_g0_probe.c src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_phxn_c.c -framework IOKit -framework CoreFoundation -lm -o $@

.PHONY: native-render-g0-probe-build check-native-render-g0-compile test-native-render-g0
native-render-g0-probe-build: build/native_render_g0_probe

check-native-render-g0-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_pm4_gfx11_render.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_pm4_phxn_c.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tools/native_render_g0_probe.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g0.c
	@echo "check-native-render-g0-compile: OK (4 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-g0: $(TEST_BIN_DIR)/test_native_render_g0 build/native_render_g0_probe
	$(TEST_BIN_DIR)/test_native_render_g0
	./build/native_render_g0_probe --dry-run
	@./build/native_render_g0_probe --live >/dev/null 2>&1; rc=$$?; \
	    if [ "$$rc" -ne 3 ]; then echo "FAIL: --live without ack exited $$rc (expected 3)"; exit 1; fi
	@echo "test-native-render-g0: OK (ASan+UBSan unit suite + dry-run probe + --live refusal gate, 0 GPU submissions)"
# ---- End Native Render G0 Prototype ----

# ---- Unified Ops CLI `nullarc-ctl` (Item 124, offline tests only, zero live mutations) ----
.PHONY: test-nullarc-ctl test-installer-transaction
test-nullarc-ctl:
	python3 -B -m unittest -v tests/test_nullarc_ctl.py
	python3 -B tests/test_onboarding_setup_oc_patch.py -v
	python3 -B tests/test_installer_transaction.py -v
	@echo "test-nullarc-ctl: OK (offline unit tests + onboarding + installer transaction + real temp renamex_np + bash -n, zero live mutations)"

# Item 310: transactional installer (hermetic fake root + strict mock tools only).
test-installer-transaction:
	python3 -B tests/test_installer_transaction.py -v
	@echo "test-installer-transaction: OK (fresh/upgrade/fault injection/rollback/recovery, zero live mutations)"
# ---- End Unified Ops CLI `nullarc-ctl` ----

# ---- Native Render G0.5 (Item 120): GFX11 IP_GFX Textured Quad Compositor Prototype ----
# Offline unit tests & --dry-run make ZERO IOKit calls, ZERO GPU submissions, and ZERO WindowServer touches.
# The standalone probe binary links nvmtl_pm4_phxn_c.c + IOKit solely for its explicitly gated
# `--live --i-understand-live-gpu` execution path (never invoked by `make test-native-render-g05`).
$(TEST_BIN_DIR)/test_native_render_g05: tests/test_native_render_g05.c tools/native_render_g05_probe.c \
        src/nmplugin/nvmtl_native_render_g05.h src/nmplugin/nvmtl_native_render_g05.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g05.c src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_pm4_compute.c -lm -o $@

build/native_render_g05_probe: tools/native_render_g05_probe.c \
        src/nmplugin/nvmtl_native_render_g05.h src/nmplugin/nvmtl_native_render_g05.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_pm4_phxn_c.h src/nmplugin/nvmtl_pm4_phxn_c.c \
        src/phxbringup/PhxNativeABI.h Makefile | build
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -Isrc/nmplugin \
	    tools/native_render_g05_probe.c src/nmplugin/nvmtl_native_render_g05.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c src/nmplugin/nvmtl_pm4_phxn_c.c \
	    -framework IOKit -framework CoreFoundation -lm -o $@

.PHONY: native-render-g05-probe-build check-native-render-g05-compile test-native-render-g05
native-render-g05-probe-build: build/native_render_g05_probe

check-native-render-g05-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g05.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tools/native_render_g05_probe.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g05.c
	@echo "check-native-render-g05-compile: OK (3 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-g05: $(TEST_BIN_DIR)/test_native_render_g05 build/native_render_g05_probe
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g05
	./build/native_render_g05_probe --dry-run
	@./build/native_render_g05_probe --live >/dev/null 2>&1; rc=$$?; \
	    if [ "$$rc" -ne 3 ]; then echo "FAIL: --live without ack exited $$rc (expected 3)"; exit 1; fi
	@echo "test-native-render-g05: OK (ASan+UBSan unit suite + dry-run probe + --live refusal gate, 0 GPU submissions)"
# ---- End Native Render G0.5 ----

# ---- Native Render G1 WindowServer Plan & Eligibility Contract (Item 128, offline only) ----
$(TEST_BIN_DIR)/test_native_render_g1_plan: tests/test_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_native_render_g1_plan.c -lm -o $@

.PHONY: check-native-render-g1-plan-compile test-native-render-g1-plan
check-native-render-g1-plan-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g1_plan.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g1_plan.c
	@echo "check-native-render-g1-plan-compile: OK (2 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-g1-plan: $(TEST_BIN_DIR)/test_native_render_g1_plan
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g1_plan
	@echo "test-native-render-g1-plan: OK (ASan+UBSan unit suite, 0 GPU submissions)"
# ---- End Native Render G1 Plan ----

# ---- Native Render G1a Runtime Opt-In Wiring (Item 166, offline only) ----
$(TEST_BIN_DIR)/test_native_render_g1_runtime: tests/test_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.h src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.h src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c -lm -o $@

.PHONY: check-native-render-g1-runtime-compile test-native-render-g1-runtime
check-native-render-g1-runtime-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_iosurface_vmidb.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g1_runtime.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g1_runtime.c
	@echo "check-native-render-g1-runtime-compile: OK (3 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-g1-runtime: $(TEST_BIN_DIR)/test_native_render_g1_runtime
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g1_runtime
	@echo "test-native-render-g1-runtime: OK (ASan+UBSan unit suite, 0 GPU submissions)"
# ---- End Native Render G1a Runtime Opt-In ----

# ---- Native Render G1 Compositor Expansion & Shadow Pixel Diff (Item 173 / P5-2, offline only) ----
# Pure-C11 ASan+UBSan unit suite + offline Metal compositor probe validation (0 GPU submissions).
$(TEST_BIN_DIR)/test_native_render_g1_compositor: tests/test_native_render_g1_compositor.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.h src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.h src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_render_shadow_diff.h src/nmplugin/nvmtl_native_render_shadow_diff.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_shadow_diff.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c -lm -o $@

.PHONY: check-native-render-g1-compositor-compile test-native-render-g1-compositor test-metal-native-render-g1-compositor-probe
check-native-render-g1-compositor-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_shadow_diff.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g1_runtime.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g1_compositor.c
	@echo "check-native-render-g1-compositor-compile: OK (3 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-g1-compositor: $(TEST_BIN_DIR)/test_native_render_g1_compositor
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g1_compositor
	@echo "test-native-render-g1-compositor: OK (ASan+UBSan compositor & shadow diff suite, 0 GPU submissions)"

test-metal-native-render-g1-compositor-probe:
	python3 -B tests/test_metal_native_render_g1_compositor_probe.py
	@echo "test-metal-native-render-g1-compositor-probe: OK (offline compositor probe compile/self-test/dry-run/refusal, 0 GPU submissions)"
# ---- End Native Render G1 Compositor Expansion & Shadow Pixel Diff ----

# ---- Native Render G2a Runtime Opt-In Wiring (Item 171, offline only) ----
# Offline unit tests link the pure-C11 G2 runtime + G2 core emitter + G1 runtime + GFX11 PM4/ABI helpers.
# Make ZERO IOKit calls, ZERO GPU submissions, and ZERO WindowServer touches.
$(TEST_BIN_DIR)/test_native_render_g2_runtime: tests/test_native_render_g2_runtime.c \
        src/nmplugin/nvmtl_native_render_g2_runtime.h src/nmplugin/nvmtl_native_render_g2_runtime.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_g2_private_mirror.h \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.h src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.h src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_native_async.c \
	    src/nmplugin/nvmtl_native_runtime.c -lm -o $@

.PHONY: check-native-render-g2-runtime-compile test-native-render-g2-runtime test-metal-native-render-g2-probe
check-native-render-g2-runtime-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only $(G2_SHAPE_SRCS)
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g2_runtime.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g2_runtime.c
	@echo "check-native-render-g2-runtime-compile: OK (2 runtime C TUs + 4 pure-C shape/adapter/mapper TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-g2-runtime: $(TEST_BIN_DIR)/test_native_render_g2_runtime
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_runtime
	@echo "test-native-render-g2-runtime: OK (ASan+UBSan unit suite, 0 GPU submissions)"

test-metal-native-render-g2-probe:
	python3 -B tests/test_metal_native_render_g2_probe.py
	@echo "test-metal-native-render-g2-probe: OK (offline Metal API 3D probe source/compile/offline tests, 0 GPU submissions)"

# Wave 10 W10-NM1 (Item 231): G2 multi-pipeline / multi-slot buffers / MTLVertexDescriptor source contract.
.PHONY: test-wave10-nm1-g2-vdesc
test-wave10-nm1-g2-vdesc:
	python3 -B tests/test_wave10_nm1_g2_vdesc.py
	@echo "test-wave10-nm1-g2-vdesc: OK (offline W10-NM1 G2 expansion source contract, 0 GPU submissions)"

# Wave 9A W9-NATIVE (Item 227): opt-in NVMTL_RENDER_G2_AIR_NIR=1 bridge from the Stage 3 AIR -> NIR Graphics
# ABI v2 dylib into the Native Render G2 runtime, structured shadow-diff[g2] telemetry, and the headless vs
# windowed CAMetalLayer present contract. Strictly offline: ASan/UBSan C suites + source/contract checks.
.PHONY: check-wave9a-g2-air-nir test-wave9a-g2-air-nir
check-wave9a-g2-air-nir:
	python3 -B tests/test_wave9a_g2_air_nir.py
	@echo "check-wave9a-g2-air-nir: OK (G2 AIR->NIR bridge, shadow-diff sink & present contract, offline)"

test-wave9a-g2-air-nir: check-wave9a-g2-air-nir

# Wave 10 W10-NM3 (Item 233): Stage 3 AIR -> NIR multi-buffer / inline-scalar / multi-texture graphics binding
# layout contract + Metal MTLFunctionConstantValues -> persistent disk ISA cache wiring. Strictly offline.
.PHONY: check-wave10-air-nir-multibuf-fc test-wave10-air-nir-multibuf-fc
check-wave10-air-nir-multibuf-fc:
	python3 -B tests/test_wave10_air_nir_multibuf_fc.py
	@echo "check-wave10-air-nir-multibuf-fc: OK (multi-buffer/scalar/multi-texture layout & FC cache wiring, offline)"

test-wave10-air-nir-multibuf-fc: check-wave10-air-nir-multibuf-fc
# ---- End Native Render G2a Runtime Opt-In Wiring ----

# ---- Native Render G2 (Item 161): GFX11 IP_GFX 3D Render Pass + Standalone 3D Probe (offline only) ----
# Offline unit tests & --dry-run make ZERO IOKit calls, ZERO GPU submissions, and ZERO WindowServer touches.
# The standalone probe binary links nvmtl_pm4_phxn_c.c + IOKit solely for its explicitly gated
# `--live --i-understand-live-gpu` execution path (never invoked by `make test-native-render-g2*`).
$(TEST_BIN_DIR)/test_native_render_g2: tests/test_native_render_g2.c \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g2.c src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c -lm -o $@

$(TEST_BIN_DIR)/test_native_render_g2_probe: tests/test_native_render_g2_probe.c \
        tools/native_render_g2_probe.c src/nmplugin/nvmtl_native_render_g2.h \
        src/nmplugin/nvmtl_native_render_g2.c src/nmplugin/nvmtl_pm4_gfx11_render_ext.h \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.c src/nmplugin/nvmtl_pm4_gfx11_render.h \
        src/nmplugin/nvmtl_pm4_gfx11_render.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_g2.c src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c -lm -o $@

build/native_render_g2_probe: tools/native_render_g2_probe.c \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_phxn_c.h src/nmplugin/nvmtl_pm4_phxn_c.c \
        src/phxbringup/PhxNativeABI.h Makefile | build
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -Isrc/nmplugin \
	    tools/native_render_g2_probe.c src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c src/nmplugin/nvmtl_pm4_phxn_c.c \
	    -framework IOKit -framework CoreFoundation -lm -o $@

.PHONY: native-render-g2-probe-build check-native-render-g2-compile test-native-render-g2 test-native-render-g2-probe
native-render-g2-probe-build: build/native_render_g2_probe

check-native-render-g2-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g2.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tools/native_render_g2_probe.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g2.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g2_probe.c
	@echo "check-native-render-g2-compile: OK (4 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-g2: $(TEST_BIN_DIR)/test_native_render_g2
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2
	@echo "test-native-render-g2: OK (ASan+UBSan unit suite, 0 GPU submissions)"

test-native-render-g2-probe: $(TEST_BIN_DIR)/test_native_render_g2_probe build/native_render_g2_probe
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_probe
	./build/native_render_g2_probe --dry-run --suite --verbose
	@./build/native_render_g2_probe --live --suite >/dev/null 2>&1; rc=$$?; \
	    if [ "$$rc" -ne 3 ]; then echo "FAIL: --live without ack exited $$rc (expected 3)"; exit 1; fi
	@echo "test-native-render-g2-probe: OK (ASan+UBSan unit suite + dry-run 4-scene probe + --live refusal gate, 0 GPU submissions)"
# ---- End Native Render G2 ----

# ---- Native Render P6-2 (Item 179): Unified Multi-Pass & RenderTarget-to-Texture Coordinator (offline only) ----
# Offline unit tests make ZERO IOKit calls, ZERO Metal/Vulkan calls, and ZERO GPU submissions.
$(TEST_BIN_DIR)/test_native_render_multipass: tests/test_native_render_multipass.c \
        src/nmplugin/nvmtl_native_render_multipass.h src/nmplugin/nvmtl_native_render_multipass.c \
        src/nmplugin/nvmtl_native_render_g2_runtime.h src/nmplugin/nvmtl_native_render_g2_runtime.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.h src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.h src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_native_render_shadow_diff.h src/nmplugin/nvmtl_native_render_shadow_diff.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_render_multipass.c \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_native_render_shadow_diff.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c -lm -o $@

.PHONY: check-native-render-multipass-compile test-native-render-multipass
check-native-render-multipass-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_multipass.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_multipass.c
	@echo "check-native-render-multipass-compile: OK (2 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-multipass: $(TEST_BIN_DIR)/test_native_render_multipass
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_multipass
	@echo "test-native-render-multipass: OK (ASan+UBSan multi-pass & shadow-diff report suite, 0 GPU submissions)"

# ---- Wave 7C / P10-3b (Item 206): G2 Textures/Clear/MSAA-Resolve + Multipass Bridge + Native Present ----
.PHONY: check-native-render-p10-3b-compile test-native-render-p10-3b
check-native-render-p10-3b-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g2_runtime.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g2.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_multipass.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_present_iosurface.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_multipass.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_g2_runtime.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_ext.c
	@echo "check-native-render-p10-3b-compile: OK (P10-3b G2 closure/multipass bridge/present TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-p10-3b: $(TEST_BIN_DIR)/test_native_render_g2_runtime $(TEST_BIN_DIR)/test_native_render_multipass $(TEST_BIN_DIR)/test_native_render_ext $(TEST_BIN_DIR)/test_native_render_g2
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2_runtime
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_multipass
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_ext
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_g2
	@echo "test-native-render-p10-3b: OK (G2 textures/clear/MSAA-resolve + multipass bridge + native present suites, 0 GPU submissions)"
# ---- End Wave 7C / P10-3b (Item 206) ----

# ---- End Native Render P6-2 (Item 179) ----

# ---- Native Render Present / MSAA / Indirect Extensions (Item 185, P7-3) ----
# Offline unit tests make ZERO IOKit calls, ZERO Metal/Vulkan calls, and ZERO GPU submissions.
$(TEST_BIN_DIR)/test_native_render_ext: tests/test_native_render_ext.c \
        src/nmplugin/nvmtl_native_present_iosurface.h src/nmplugin/nvmtl_native_present_iosurface.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_native_present_iosurface.c -o $@

.PHONY: check-native-render-ext-compile test-native-render-ext
check-native-render-ext-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_present_iosurface.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_pm4_gfx11_render_ext.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_render_ext.c
	@echo "check-native-render-ext-compile: OK (3 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-render-ext: $(TEST_BIN_DIR)/test_native_render_ext
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_render_ext
	@echo "test-native-render-ext: OK (ASan+UBSan Present/MSAA/indirect suite, 0 GPU submissions)"
# ---- End Native Render P7-3 (Item 185) ----

# ---- Hardware Generalization Phase 1 (Item 126): RDNA3/3.5 profiles, VRAM planner, machine quirks & probe ----
HW_GEN_SRCS = src/common/phx_hw_profiles.c \
              src/common/phx_vram_policy.c \
              src/common/phx_machine_quirks.c
HW_GEN_HDRS = src/common/phx_hw_profiles.h \
              src/common/phx_vram_policy.h \
              src/common/phx_machine_quirks.h

$(TEST_BIN_DIR)/test_hw_generalization: tests/test_hw_generalization.c $(HW_GEN_SRCS) $(HW_GEN_HDRS) Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/common $< $(HW_GEN_SRCS) -o $@

.PHONY: check-hw-gen-compile test-hw-gen
check-hw-gen-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/common -fsyntax-only src/common/phx_hw_profiles.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/common -fsyntax-only src/common/phx_vram_policy.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/common -fsyntax-only src/common/phx_machine_quirks.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/common -fsyntax-only tests/test_hw_generalization.c
	@echo "check-hw-gen-compile: OK (4 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-hw-gen: $(TEST_BIN_DIR)/test_hw_generalization
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_hw_generalization
	python3 -B tests/test_nullarc_probe_hw.py
	@echo "test-hw-gen: OK (ASan+UBSan C11 suite + Python probe matrix tests)"
# ---- End Hardware Generalization Phase 1 ----

# ---- Per-Context GPU Hang Isolation & Self-Healing Recovery (Item 127, offline only) ----
$(TEST_BIN_DIR)/test_ctx_recovery: tests/test_ctx_recovery.c \
        src/common/phx_ctx_recovery.h src/common/phx_ctx_recovery.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/common $< src/common/phx_ctx_recovery.c -o $@

.PHONY: check-ctx-recovery-compile test-ctx-recovery
check-ctx-recovery-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -pedantic -Isrc/common -fsyntax-only src/common/phx_ctx_recovery.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/common -fsyntax-only tests/test_ctx_recovery.c
	@echo "check-ctx-recovery-compile: OK (pure C11 strict, 0 warnings)"

test-ctx-recovery: $(TEST_BIN_DIR)/test_ctx_recovery
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_ctx_recovery
# ---- End Per-Context GPU Hang Isolation & Self-Healing Recovery ----

# ---- VCN Browser & System Media Takeover Audit (Item 130, read-only offline tests, zero GPU submits) ----
.PHONY: test-vcn-browser-audit
test-vcn-browser-audit:
	python3 -B -m unittest -v tests/test_vcn_vt_takeover_audit.py
	python3 -B tools/vcn_vt_takeover_audit.py --offline --json >/dev/null
	@echo "test-vcn-browser-audit: OK (offline sandbox/VT/source audit unit tests, zero GPU submits)"
# ---- End VCN Browser & System Media Takeover Audit ----

# ---- Sleep/Wake & External Display Topology Audit (Item 129, read-only & offline tests) ----
.PHONY: test-sleep-display-audit
test-sleep-display-audit:
	python3 -B -m unittest -v tests/test_audit_sleep_display_topo.py
	@echo "test-sleep-display-audit: OK (offline synthetic fixtures + PII scrubber, zero live mutations)"
# ---- End Sleep/Wake & External Display Topology Audit ----

# ---- v0.8.0 Release Pipeline, Benchmark Dashboard & Wave 6 Final Acceptance Automation (Item 177, 100% offline) ----
.PHONY: test-wave6-staging test-v080-release-automation
test-wave6-staging:
	nice -n 15 python3 -B -m unittest -v tests/test_wave6_staging_checker.py
	nice -n 15 python3 -B tools/release/verify_wave6_staging.py --synthetic-fixture --dry-run --json >/dev/null
	@echo "test-wave6-staging: OK (offline Wave 6 staging/rollback dry-run verifier, zero live mutations)"

test-v080-release-automation: test-wave6-staging
	nice -n 15 python3 -B -m unittest -v \
	    tests/test_release_v080_pipeline.py \
	    tests/test_nullarc_bench_wave6.py \
	    tests/test_nullarc_compat_matrix.py \
	    tests/test_nullarc_bench_dashboard.py \
	    tests/test_recovery_and_release.py
	nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --check-privacy-audit --json >/dev/null
	nice -n 15 python3 -B tools/nullarc_compat_matrix.py --dry-run --format json >/dev/null
	@echo "test-v080-release-automation: OK (v0.8.0 release + Wave 6 Final bench/compat/staging offline gates)"
# ---- End v0.8.0 Release Pipeline & Wave 6 Final Acceptance Automation ----

# ---- Wave 7 / v0.9.0 Staging Verifier & Release Bundle Gates (Wave 7C / P13-E, 100% offline) ----
.PHONY: test-wave7-staging test-v090-release-automation
test-wave7-staging:
	nice -n 15 python3 -B -m unittest -v tests/test_wave7_staging.py
	nice -n 15 python3 -B tools/release/verify_wave7_staging.py --self-test --json >/dev/null
	@echo "test-wave7-staging: OK (offline Wave 7 staging/rollback dry-run verifier + self-test, zero live mutations)"

test-v090-release-automation: test-wave7-staging
	nice -n 15 python3 -B -m unittest -v tests/test_build_release_bundle.py
	nice -n 15 python3 -B tools/build_release_bundle.py --version v0.9.0 --synthetic-fixture --dry-run --json >/dev/null
	nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --json >/dev/null
	@echo "test-v090-release-automation: OK (v0.9.0 release profile + Wave 7 staging/docs offline gates)"
# ---- End Wave 7 / v0.9.0 Staging Verifier & Release Bundle Gates ----

# ---- Unified Offline CI Gate & Read-Only Host Health Check (Item 176, strictly offline / read-only) ----
.PHONY: test-health-and-ci offline-ci offline-ci-dry-run health-check
test-health-and-ci:
	nice -n 15 python3 -B -m unittest -v tests/test_nullarc_health_and_ci.py
	@echo "test-health-and-ci: OK (offline mock health fixtures + CI runner unit tests)"

offline-ci-dry-run:
	nice -n 15 python3 -B tools/nullarc_offline_ci.py --dry-run --jobs 2

offline-ci:
	nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2

health-check:
	nice -n 15 python3 -B tools/nullarc_health_check.py
# ---- End Unified Offline CI Gate & Read-Only Host Health Check ----

# ---- Item 182 (P6-5): Darwin RADV Winsys & Context Resilience / GPU Hang Diagnostics (offline only) ----
$(TEST_BIN_DIR)/test_winsys_resilience_hang_diag: tests/test_winsys_resilience_hang_diag.cpp \
        tests/fake_surf_share.h \
        src/winsys/radv_r3n_winsys.cpp src/winsys/radv_r3n_winsys.h \
        src/uapi/r3n_user_client.cpp src/uapi/phx_surf_share_client.cpp \
        src/common/phx_ctx_recovery.c src/common/phx_ctx_recovery.h \
        src/nmplugin/nvmtl_ctx_resilience.h src/nmplugin/nvmtl_cmd_refusal.h \
        src/nmplugin/nvmtl_completion.h src/nmplugin/nvmtl_upload_ring.h \
        src/nmplugin/nvmtl_log_failure.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/common -c src/common/phx_ctx_recovery.c \
	    -o $(TEST_BIN_DIR)/phx_ctx_recovery_winsys_diag.o
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(INCLUDES) \
	    -Isrc/nmplugin -Isrc/common tests/test_winsys_resilience_hang_diag.cpp \
	    src/winsys/radv_r3n_winsys.cpp src/uapi/r3n_user_client.cpp \
	    src/uapi/phx_surf_share_client.cpp $(TEST_BIN_DIR)/phx_ctx_recovery_winsys_diag.o \
	    -framework IOKit -framework CoreFoundation -o $@

.PHONY: check-winsys-compile test-winsys-resilience-hang-diag
check-winsys-compile:
	$(CXX) $(CXXFLAGS) $(INCLUDES) -fsyntax-only src/winsys/radv_r3n_winsys.cpp
	$(CXX) $(CXXFLAGS) $(INCLUDES) -Isrc/nmplugin -Isrc/common -fsyntax-only tests/test_winsys_resilience_hang_diag.cpp
	@echo "check-winsys-compile: OK (radv_r3n_winsys + resilience test TU, -Wall -Wextra -Werror, 0 warnings)"

test-winsys-resilience-hang-diag: $(TEST_BIN_DIR)/test_winsys_resilience_hang_diag
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_winsys_resilience_hang_diag
# ---- End Item 182 (P6-5) ----

# ---- Item 186 (P8-1): Standalone Native Metal Device Layer & Command Scheduler (offline only) ----
$(TEST_BIN_DIR)/test_native_device_cmdsched: tests/test_native_device_cmdsched.c \
        src/nmplugin/nvmtl_native_device.h src/nmplugin/nvmtl_native_device.c \
        src/nmplugin/nvmtl_native_cmdsched.h src/nmplugin/nvmtl_native_cmdsched.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_native_device.c \
	    src/nmplugin/nvmtl_native_cmdsched.c -o $@

.PHONY: test-native-device-cmdsched
test-native-device-cmdsched: $(TEST_BIN_DIR)/test_native_device_cmdsched
	$(TEST_BIN_DIR)/test_native_device_cmdsched
# ---- End Item 186 (P8-1) ----

# ---- Item 190 (P8-5): Native Metal ICB & Occlusion/Timestamp Query Foundation (offline only) ----
$(TEST_BIN_DIR)/test_native_icb_query: tests/test_native_icb_query.c \
        src/nmplugin/nvmtl_native_icb.h src/nmplugin/nvmtl_native_icb.c \
        src/nmplugin/nvmtl_native_query.h src/nmplugin/nvmtl_native_query.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_native_icb.c \
	    src/nmplugin/nvmtl_native_query.c -o $@

.PHONY: test-native-icb-query
test-native-icb-query: $(TEST_BIN_DIR)/test_native_icb_query
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_icb_query
# ---- End Item 190 (P8-5) ----

# ---- Item 189 (P8-4): Standalone Native Metal Core Runtime Orchestrator (offline only) ----
$(TEST_BIN_DIR)/test_native_core_runtime: tests/test_native_core_runtime.c \
        src/nmplugin/nvmtl_native_core_runtime.h src/nmplugin/nvmtl_native_core_runtime.c \
        src/nmplugin/nvmtl_native_device.h src/nmplugin/nvmtl_native_device.c \
        src/nmplugin/nvmtl_native_cmdsched.h src/nmplugin/nvmtl_native_cmdsched.c \
        src/nmplugin/nvmtl_native_isa_cache.h src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_native_scratch.h src/nmplugin/nvmtl_native_scratch.c \
        src/nmplugin/nvmtl_native_heap.h src/nmplugin/nvmtl_native_heap.c \
        src/nmplugin/nvmtl_native_sync.h src/nmplugin/nvmtl_native_sync.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_core_runtime.c \
	    src/nmplugin/nvmtl_native_device.c \
	    src/nmplugin/nvmtl_native_cmdsched.c \
	    src/nmplugin/nvmtl_native_isa_cache.c \
	    src/nmplugin/nvmtl_native_scratch.c \
	    src/nmplugin/nvmtl_native_heap.c \
	    src/nmplugin/nvmtl_native_sync.c -o $@

.PHONY: test-native-core-runtime
test-native-core-runtime: $(TEST_BIN_DIR)/test_native_core_runtime
	$(TEST_BIN_DIR)/test_native_core_runtime
# ---- End Item 189 (P8-4) ----

# ---- Item 188 (P8-3): Native Metal Argument Buffers (Tier 1/2) & Function Constants (offline only) ----
$(TEST_BIN_DIR)/test_native_argbuf_funcconst: tests/test_native_argbuf_funcconst.c \
        src/nmplugin/nvmtl_native_argbuf.h src/nmplugin/nvmtl_native_argbuf.c \
        src/nmplugin/nvmtl_native_funcconst.h src/nmplugin/nvmtl_native_funcconst.c \
        src/nmplugin/nvmtl_native_isa_cache.h src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_argbuf.c \
	    src/nmplugin/nvmtl_native_funcconst.c \
	    src/nmplugin/nvmtl_native_isa_cache.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c -lm -lpthread -o $@

.PHONY: test-native-argbuf-funcconst
test-native-argbuf-funcconst: $(TEST_BIN_DIR)/test_native_argbuf_funcconst
	$(TEST_BIN_DIR)/test_native_argbuf_funcconst
# ---- End Item 188 (P8-3) ----


# ---- Item 191 (P9-1): Unified Opt-In Native Metal Execution Bus (offline only) ----
$(TEST_BIN_DIR)/test_native_metal_bus: tests/test_native_metal_bus.c \
        src/nmplugin/nvmtl_native_metal_bus.h src/nmplugin/nvmtl_native_metal_bus_objc.h \
        src/nmplugin/nvmtl_native_metal_bus.c src/nmplugin/nvmtl_native_metal_bus_objc.c \
        src/nmplugin/nvmtl_native_phx_transport.h src/nmplugin/nvmtl_native_phx_transport.c \
        src/nmplugin/nvmtl_native_core_runtime.h src/nmplugin/nvmtl_native_core_runtime.c \
        src/nmplugin/nvmtl_native_device.h src/nmplugin/nvmtl_native_device.c \
        src/nmplugin/nvmtl_native_cmdsched.h src/nmplugin/nvmtl_native_cmdsched.c \
        src/nmplugin/nvmtl_native_isa_cache.h src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_native_scratch.h src/nmplugin/nvmtl_native_scratch.c \
        src/nmplugin/nvmtl_native_heap.h src/nmplugin/nvmtl_native_heap.c \
        src/nmplugin/nvmtl_native_sync.h src/nmplugin/nvmtl_native_sync.c \
        src/nmplugin/nvmtl_native_blit.h src/nmplugin/nvmtl_native_blit.c \
        src/nmplugin/nvmtl_native_argbuf.h src/nmplugin/nvmtl_native_argbuf.c \
        src/nmplugin/nvmtl_native_funcconst.h src/nmplugin/nvmtl_native_funcconst.c \
        src/nmplugin/nvmtl_native_render_multipass.h src/nmplugin/nvmtl_native_render_multipass.c \
        src/nmplugin/nvmtl_native_render_g2_runtime.h src/nmplugin/nvmtl_native_render_g2_runtime.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.h src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.h src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_native_render_shadow_diff.h src/nmplugin/nvmtl_native_render_shadow_diff.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_air_nir_isa_cache.h src/nmplugin/nvmtl_air_nir_isa_cache.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_native_present_iosurface.h src/nmplugin/nvmtl_native_present_iosurface.c \
        src/nmplugin/nvmtl_native_icb.h src/nmplugin/nvmtl_native_icb.c \
        src/nmplugin/nvmtl_native_query.h src/nmplugin/nvmtl_native_query.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_metal_bus.c \
	    src/nmplugin/nvmtl_native_metal_bus_objc.c \
	    src/nmplugin/nvmtl_native_phx_transport.c \
	    src/nmplugin/nvmtl_native_core_runtime.c \
	    src/nmplugin/nvmtl_native_device.c \
	    src/nmplugin/nvmtl_native_cmdsched.c \
	    src/nmplugin/nvmtl_native_isa_cache.c \
	    src/nmplugin/nvmtl_native_scratch.c \
	    src/nmplugin/nvmtl_native_heap.c \
	    src/nmplugin/nvmtl_native_sync.c \
	    src/nmplugin/nvmtl_native_blit.c \
	    src/nmplugin/nvmtl_native_argbuf.c \
	    src/nmplugin/nvmtl_native_funcconst.c \
	    src/nmplugin/nvmtl_native_render_multipass.c \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_native_render_shadow_diff.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_air_nir_isa_cache.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_native_present_iosurface.c \
	    src/nmplugin/nvmtl_native_icb.c \
	    src/nmplugin/nvmtl_native_query.c -lm -lpthread -framework IOKit -framework CoreFoundation -o $@

$(TEST_BIN_DIR)/test_native_bus_phx_bridge: tests/test_native_bus_phx_bridge.c \
        src/nmplugin/nvmtl_native_metal_bus_objc.h src/nmplugin/nvmtl_native_metal_bus_objc.c \
        src/nmplugin/nvmtl_native_metal_bus.h src/nmplugin/nvmtl_native_metal_bus.c \
        src/nmplugin/nvmtl_native_phx_transport.h src/nmplugin/nvmtl_native_phx_transport.c \
        src/nmplugin/nvmtl_native_core_runtime.c \
        src/nmplugin/nvmtl_native_device.c \
        src/nmplugin/nvmtl_native_cmdsched.c \
        src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_native_scratch.c \
        src/nmplugin/nvmtl_native_heap.c \
        src/nmplugin/nvmtl_native_sync.c \
        src/nmplugin/nvmtl_native_blit.c \
        src/nmplugin/nvmtl_native_argbuf.c \
        src/nmplugin/nvmtl_native_funcconst.c \
        src/nmplugin/nvmtl_native_render_multipass.c \
        src/nmplugin/nvmtl_native_render_g2_runtime.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_native_render_shadow_diff.c \
        src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_air_nir_isa_cache.h src/nmplugin/nvmtl_air_nir_isa_cache.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_native_present_iosurface.c \
        src/nmplugin/nvmtl_native_icb.c \
        src/nmplugin/nvmtl_native_query.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_metal_bus.c \
	    src/nmplugin/nvmtl_native_metal_bus_objc.c \
	    src/nmplugin/nvmtl_native_phx_transport.c \
	    src/nmplugin/nvmtl_native_core_runtime.c \
	    src/nmplugin/nvmtl_native_device.c \
	    src/nmplugin/nvmtl_native_cmdsched.c \
	    src/nmplugin/nvmtl_native_isa_cache.c \
	    src/nmplugin/nvmtl_native_scratch.c \
	    src/nmplugin/nvmtl_native_heap.c \
	    src/nmplugin/nvmtl_native_sync.c \
	    src/nmplugin/nvmtl_native_blit.c \
	    src/nmplugin/nvmtl_native_argbuf.c \
	    src/nmplugin/nvmtl_native_funcconst.c \
	    src/nmplugin/nvmtl_native_render_multipass.c \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_native_render_shadow_diff.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_air_nir_isa_cache.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_native_present_iosurface.c \
	    src/nmplugin/nvmtl_native_icb.c \
	    src/nmplugin/nvmtl_native_query.c -lm -lpthread -framework IOKit -framework CoreFoundation -o $@

.PHONY: test-native-bus-phx-bridge
test-native-bus-phx-bridge: $(TEST_BIN_DIR)/test_native_bus_phx_bridge
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_bus_phx_bridge
	python3 -B tests/test_native_bus_transport_init_contract.py
	@echo "test-native-bus-phx-bridge: OK (production borrowed/owned PhxBringup transport lifecycle + W8 contract, 0 live IOKit calls)"

.PHONY: check-native-metal-bus-compile test-native-metal-bus
check-native-metal-bus-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_metal_bus.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_metal_bus_objc.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_metal_bus.c
	@echo "check-native-metal-bus-compile: OK (3 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-metal-bus: $(TEST_BIN_DIR)/test_native_metal_bus
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_metal_bus
	@echo "test-native-metal-bus: OK (ASan+UBSan unified bus suite, 0 GPU submissions)"
# ---- End Item 191 (P9-1) ----
# ---- Item 193 (P9-3): Unified Native Metal C11 offline regression sweep (strictly offline, 0 GPU submissions) ----
# Runs every standalone Native Metal C11 suite (compute, blit/blit-engine, render G0/G0.5/G1/G2, multi-pass,
# render extensions, ISA cache, scratch/heap/sync, device/cmd-sched, argbuf/funcconst, ICB/query, core runtime)
# in sequence under `nice -n 15` with `-j1` so `build/` objects never race. Never touches the live system.
NATIVE_METAL_ALL_TARGETS = \
	check-native-compute-compile \
	check-native-compute-r3n \
	check-native-blit-compile \
	check-native-render-g0-compile \
	check-native-render-g05-compile \
	check-native-render-g1-plan-compile \
	check-native-render-g1-runtime-compile \
	check-native-render-g1-compositor-compile \
	check-native-render-g2-compile \
	check-native-render-g2-runtime-compile \
	check-native-render-multipass-compile \
	check-native-render-p10-3b-compile \
	check-native-render-ext-compile \
	check-native-metal-bus-compile \
	test-native-compute-backend \
	test-native-compute-p3 \
	test-metal-native-compute-p3-probe \
	test-native-blit \
	test-native-render-g0 \
	test-native-render-g05 \
	test-native-render-g1-plan \
	test-native-render-g1-runtime \
	test-native-render-g1-compositor \
	test-metal-native-render-g1-compositor-probe \
	test-native-iosurface-vmidb-shadowdiff \
	test-native-render-g2 \
	test-native-render-g2-probe \
	test-native-render-g2-runtime \
	test-metal-native-render-g2-probe \
	test-native-render-multipass \
	test-native-render-ext \
	test-native-render-p10-3b \
	test-native-isa-cache \
	test-native-scratch-heap-sync \
	test-native-device-cmdsched \
	test-native-argbuf-funcconst \
	test-native-icb-query \
	test-native-core-runtime \
	test-native-metal-bus \
	test-native-bus-phx-bridge \
	check-native-present-closure-compile \
	test-native-present-closure \
	test-metal-native-present-probe \
	test-metal-native-bus-takeover-probe \
	test-wave12-nm1 \
	test-wave13-nm2 \
	test-wave13-nm1 \
	test-wave14-nm2

.PHONY: test-native-all
test-native-all:
	@set -e; \
	for t in $(NATIVE_METAL_ALL_TARGETS); do \
		echo "=== [test-native-all] $$t ==="; \
		nice -n 15 $(MAKE) -j1 $$t || exit 1; \
	done; \
	echo "test-native-all: OK ($$(echo $(NATIVE_METAL_ALL_TARGETS) | wc -w | tr -d ' ') standalone Native Metal C11 offline targets, 0 GPU submissions)"
# ---- End Item 193 (P9-3) ----
# ---- Item 194 (P9-4): Direct PhxBringup Kernel Transport Adapter & IOKit ABI Golden Validator (offline only) ----
$(TEST_BIN_DIR)/test_native_phx_transport: tests/test_native_phx_transport.c \
        src/nmplugin/nvmtl_native_phx_transport.h src/nmplugin/nvmtl_native_phx_transport.c \
        src/nmplugin/nvmtl_native_device.h src/nmplugin/nvmtl_native_device.c \
        src/nmplugin/nvmtl_native_cmdsched.h src/nmplugin/nvmtl_native_cmdsched.c \
        src/nmplugin/nvmtl_native_core_runtime.h src/nmplugin/nvmtl_native_core_runtime.c \
        src/nmplugin/nvmtl_native_isa_cache.h src/nmplugin/nvmtl_native_isa_cache.c \
        src/nmplugin/nvmtl_native_scratch.h src/nmplugin/nvmtl_native_scratch.c \
        src/nmplugin/nvmtl_native_heap.h src/nmplugin/nvmtl_native_heap.c \
        src/nmplugin/nvmtl_native_sync.h src/nmplugin/nvmtl_native_sync.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_phx_transport.c \
	    src/nmplugin/nvmtl_native_device.c \
	    src/nmplugin/nvmtl_native_cmdsched.c \
	    src/nmplugin/nvmtl_native_core_runtime.c \
	    src/nmplugin/nvmtl_native_isa_cache.c \
	    src/nmplugin/nvmtl_native_scratch.c \
	    src/nmplugin/nvmtl_native_heap.c \
	    src/nmplugin/nvmtl_native_sync.c -framework IOKit -framework CoreFoundation -o $@

.PHONY: test-native-phx-transport test-strict-bootstrap-proxy
test-native-phx-transport: $(TEST_BIN_DIR)/test_native_phx_transport
	$(TEST_BIN_DIR)/test_native_phx_transport
$(TEST_BIN_DIR)/test_strict_bootstrap_proxy: tests/test_strict_bootstrap_proxy.c src/nmplugin/nvmtl_native_objc_bridge.c src/nmplugin/nvmtl_native_phx_transport.c src/nmplugin/nvmtl_native_device.c src/nmplugin/nvmtl_native_cmdsched.c src/nmplugin/nvmtl_native_core_runtime.c src/nmplugin/nvmtl_native_isa_cache.c src/nmplugin/nvmtl_native_scratch.c src/nmplugin/nvmtl_native_heap.c src/nmplugin/nvmtl_native_sync.c
	@mkdir -p $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -Isrc/nmplugin -Isrc $^ -framework IOKit -framework CoreFoundation -o $@
test-strict-bootstrap-proxy: $(TEST_BIN_DIR)/test_strict_bootstrap_proxy
	$<
# ---- End Item 194 (P9-4) ----

# ---- Wave 7A / P12-1 (Item 199): WindowServer 120Hz NVMTLDriver CPU Hot-Path Optimization (offline only) ----
.PHONY: check-ws-hotpath-compile
check-ws-hotpath-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_ws_hotpath.c
	@echo "check-ws-hotpath-compile: OK (nvmtl_ws_hotpath.c, strict C11, 0 warnings)"

$(TEST_BIN_DIR)/test_ws_hotpath: tests/test_ws_hotpath.c \
        src/nmplugin/nvmtl_ws_hotpath.h src/nmplugin/nvmtl_ws_hotpath.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_ws_hotpath.c -lpthread -o $@

$(TEST_BIN_DIR)/bench_ws_hotpath: tests/test_ws_hotpath.c \
        src/nmplugin/nvmtl_ws_hotpath.h src/nmplugin/nvmtl_ws_hotpath.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_ws_hotpath.c -lpthread -o $@

.PHONY: test-ws-hotpath
test-ws-hotpath: check-ws-hotpath-compile $(TEST_BIN_DIR)/test_ws_hotpath
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_ws_hotpath

.PHONY: bench-ws-hotpath
bench-ws-hotpath: $(TEST_BIN_DIR)/bench_ws_hotpath
	$(TEST_BIN_DIR)/bench_ws_hotpath --bench
# ---- End Item 199 (Wave 7A / P12-1) ----

# ---- Wave 8B (Item 221): 120Hz WindowServer stutter root-fix offline regressions ----
# RC1: _scheduleAfterPublish policy (WindowServer + kernel marks must not defer Scheduled).
$(TEST_BIN_DIR)/test_ws_schedule_after_writes: tests/test_ws_schedule_after_writes.c \
        src/nmplugin/nvmtl_app_profile.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< -o $@

.PHONY: test-ws-schedule-after-writes
test-ws-schedule-after-writes: $(TEST_BIN_DIR)/test_ws_schedule_after_writes
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_ws_schedule_after_writes

# RC2 + Item 229: surface-keep caps, process-scoped defaults, per-root byte accounting, LRU eviction, telemetry formatting.
$(TEST_BIN_DIR)/test_nmplugin_surface_keep: tests/test_nmplugin_surface_keep.c \
        src/nmplugin/nvmtl_surface_keep.h src/nmplugin/nvmtl_ws_hotpath.h \
        src/nmplugin/nvmtl_ws_hotpath.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< src/nmplugin/nvmtl_ws_hotpath.c -lpthread -o $@

.PHONY: test-nmplugin-surface-keep
test-nmplugin-surface-keep: $(TEST_BIN_DIR)/test_nmplugin_surface_keep
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_nmplugin_surface_keep

.PHONY: test-nmplugin-memory-elasticity
test-nmplugin-memory-elasticity:
	python3 -B tests/test_nmplugin_memory_elasticity.py

# RC3: WAITSEQ zero-timeout must stay a non-blocking query.
$(TEST_BIN_DIR)/test_nmplugin_phxn_wait_zero: tests/test_nmplugin_phxn_wait_zero.c \
        src/nmplugin/nvmtl_phxn_wait_policy.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< -o $@

.PHONY: test-nmplugin-phxn-wait-zero
test-nmplugin-phxn-wait-zero: $(TEST_BIN_DIR)/test_nmplugin_phxn_wait_zero
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_nmplugin_phxn_wait_zero
# ---- End Wave 8B (Item 221) ----

# ---- Wave 7A / P10-3a (Item 198): IOSurface VMID-B Selector-23 Import & Live Shadow-Diff (offline only) ----
$(TEST_BIN_DIR)/test_native_iosurface_vmidb_shadowdiff: tests/test_native_iosurface_vmidb_shadowdiff.c \
        src/nmplugin/nvmtl_native_iosurface_vmidb.h src/nmplugin/nvmtl_native_iosurface_vmidb.c \
        src/nmplugin/nvmtl_native_phx_transport.h src/nmplugin/nvmtl_native_phx_transport.c \
        src/nmplugin/nvmtl_native_device.h src/nmplugin/nvmtl_native_device.c \
        src/nmplugin/nvmtl_native_render_g1_runtime.h src/nmplugin/nvmtl_native_render_g1_runtime.c \
        src/nmplugin/nvmtl_native_render_g1_plan.h src/nmplugin/nvmtl_native_render_g1_plan.c \
        src/nmplugin/nvmtl_native_render_g1_exec.h src/nmplugin/nvmtl_native_render_g1_exec.c \
        src/nmplugin/nvmtl_native_render_g2_runtime.h src/nmplugin/nvmtl_native_render_g2_runtime.c \
        $(G2_SHAPE_SRCS) $(G2_SHAPE_HDRS) \
        src/nmplugin/nvmtl_native_render_g2.h src/nmplugin/nvmtl_native_render_g2.c \
        src/nmplugin/nvmtl_pm4_gfx11_render_ext.h src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
        src/nmplugin/nvmtl_native_render_shadow_diff.h src/nmplugin/nvmtl_native_render_shadow_diff.c \
        src/nmplugin/nvmtl_air_nir_loader.h src/nmplugin/nvmtl_air_nir_loader.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_iosurface_vmidb.c \
	    src/nmplugin/nvmtl_native_phx_transport.c \
	    src/nmplugin/nvmtl_native_device.c \
	    src/nmplugin/nvmtl_native_render_g1_runtime.c \
	    src/nmplugin/nvmtl_native_render_g1_plan.c \
	    src/nmplugin/nvmtl_native_render_g1_exec.c \
	    src/nmplugin/nvmtl_native_render_g2_runtime.c \
	    $(G2_SHAPE_SRCS) \
	    src/nmplugin/nvmtl_native_render_g2.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
	    src/nmplugin/nvmtl_native_render_shadow_diff.c \
	    src/nmplugin/nvmtl_air_nir_loader.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
	    src/nmplugin/nvmtl_pm4_compute.c \
	    -framework IOKit -framework CoreFoundation -lm -lpthread -o $@

.PHONY: check-native-iosurface-vmidb-compile test-native-iosurface-vmidb-shadowdiff
check-native-iosurface-vmidb-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_iosurface_vmidb.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_phx_transport.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_shadow_diff.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_iosurface_vmidb_shadowdiff.c
	@echo "check-native-iosurface-vmidb-compile: OK (4 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-iosurface-vmidb-shadowdiff: $(TEST_BIN_DIR)/test_native_iosurface_vmidb_shadowdiff
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_iosurface_vmidb_shadowdiff
	@echo "test-native-iosurface-vmidb-shadowdiff: OK (ASan/UBSan IOSurface VMID-B + live shadow-diff suite, 0 GPU submissions)"
# ---- End Wave 7A / P10-3a (Item 198) ----


# ---- Item 210 (P13-E): upstream Issue #63/#57 res2 budget/eviction/timeout + nvlog stack hardening ----
.PHONY: check-nmplugin-res2-guard-compile
check-nmplugin-res2-guard-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_res2_guard.c
	@echo "check-nmplugin-res2-guard-compile: OK (nvmtl_res2_guard.c, strict C11, 0 warnings)"

$(TEST_BIN_DIR)/test_nmplugin_res2_guard: tests/test_nmplugin_res2_guard.c \
        src/nmplugin/nvmtl_res2_guard.h src/nmplugin/nvmtl_res2_guard.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -fno-omit-frame-pointer -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_res2_guard.c -o $@

.PHONY: test-nmplugin-res2-guard
test-nmplugin-res2-guard: check-nmplugin-res2-guard-compile $(TEST_BIN_DIR)/test_nmplugin_res2_guard
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_nmplugin_res2_guard

$(TEST_BIN_DIR)/test_nmplugin_nvlog_stack: tests/test_nmplugin_nvlog_stack.c \
        src/nmplugin/nvmtl_nvlog_safe.h Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -fno-omit-frame-pointer -pthread -Isrc/nmplugin \
	    $< -o $@

.PHONY: test-nmplugin-nvlog-stack
test-nmplugin-nvlog-stack: $(TEST_BIN_DIR)/test_nmplugin_nvlog_stack
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_nmplugin_nvlog_stack

.PHONY: test-phoenix-surface-visibility-probe
test-phoenix-surface-visibility-probe:
	python3 -B tests/test_phoenix_surface_visibility_probe.py
	@echo "test-phoenix-surface-visibility-probe: OK (offline --help/--dry-run/--self-test, 0 live GPU calls)"


# ---- Wave 8A / W8-N1 + W8-N2 (Item 218): Native Bus Transport Init, G2 IOSurface Shadow-Diff & Present Closure ----
$(TEST_BIN_DIR)/test_native_present_closure: tests/test_native_present_closure.c \
        src/nmplugin/nvmtl_native_present_iosurface.h src/nmplugin/nvmtl_native_present_iosurface.c \
        src/nmplugin/nvmtl_pm4_gfx11_render.h src/nmplugin/nvmtl_pm4_gfx11_render.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_present_iosurface.c \
	    src/nmplugin/nvmtl_pm4_gfx11_render.c -o $@

.PHONY: check-native-present-closure-compile test-native-present-closure test-metal-native-present-probe test-metal-native-bus-takeover-probe
check-native-present-closure-compile:
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_present_iosurface.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_metal_bus_objc.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only src/nmplugin/nvmtl_native_render_g2_runtime.c
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/nmplugin -fsyntax-only tests/test_native_present_closure.c
	@echo "check-native-present-closure-compile: OK (4 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)"

test-native-present-closure: check-native-present-closure-compile $(TEST_BIN_DIR)/test_native_present_closure
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_native_present_closure
	@echo "test-native-present-closure: OK (ASan/UBSan NVMTL_RENDER_PRESENT=1 gate/telemetry/fail-closed suite, 0 GPU submissions)"

test-metal-native-present-probe:
	python3 -B tests/test_metal_native_present_probe.py
	@echo "test-metal-native-present-probe: OK (offline CAMetalLayer drawable present probe source/compile/offline tests, 0 GPU submissions)"

test-metal-native-bus-takeover-probe:
	python3 -B tests/test_metal_native_bus_takeover_probe.py
	@echo "test-metal-native-bus-takeover-probe: OK (offline W10-NM2 Blit/Sync TAKEOVER probe source/compile/CLI suite, 0 GPU submissions)"
# ---- End Wave 8A / W8-N1 + W8-N2 (Item 218) ----

# ---- Item 317: standalone AIR cold/warm byte-to-text gateway (isolated versioned C ABI, offline only) ----
ITEM317_GATEWAY_DYLIB = build/item317/libnullarc_air_gateway.dylib

.PHONY: build-item317-air-cache-gateway
build-item317-air-cache-gateway:
	sh tools/item317_air_cache_gateway/build_gateway.sh $(ITEM317_GATEWAY_DYLIB)
	@echo "build-item317-air-cache-gateway: OK (standalone libnullarc_air_gateway.dylib: gateway + original pure-C decoder, exported gateway ABI only; strictly offline)"

.PHONY: test-item317-air-cache-gateway
test-item317-air-cache-gateway:
	python3 -B tests/test_item317_air_cache_gateway.py
	@echo "test-item317-air-cache-gateway: OK (cold/warm gateway ABI, distinct versioned cache namespace + identity binding, corruption/swap/truncation/oversize/concurrency/unwritable/legacy isolation, decoder bypass proof, nm/otool/link audit; frontend compile when MESA_DIR/MESA_BUILD set; strictly offline)"

check-wave18c: test-item317-air-cache-gateway

# ---- Item 318: production opt-in strict LLVM-free AIR loader + gateway v2 ----
.PHONY: test-item318-air-strict-loader
test-item318-air-strict-loader:
	python3 -B tests/test_item318_air_strict_loader.py
	@echo "test-item318-air-strict-loader: OK (production strict loader wiring + gateway v2 cold/warm/corrupt/missing-dependency/unsupported forbidden-call counters, minimal nm/otool dependency audit, legacy cache untouched; frontend compile when MESA_DIR/MESA_BUILD set; strictly offline)"

check-wave18c: test-item318-air-strict-loader

# ---- Item 323: strict native Metal AIR compute pipeline + offline capture ----
.PHONY: test-item323-air-compute-capture
test-item323-air-compute-capture:
	python3 -B tests/test_item323_air_compute_capture.py
	@echo "test-item323-air-compute-capture: OK (gateway v3 BUFFER_OPS uint buffer read/add/write subset + isolated air-cache-gateway-v3, strict compile NVSC v2, pure-C strict compute pipeline/capture ABI/ISA/binding/lifetime/bounds validation with native dispatch preparation and PM4 packet-walk gate, Objective-C strict wiring/order audit, Mesa release/debug parity when MESA_DIR/MESA_BUILD set; strictly offline, no GPU submission)"

check-wave18c: test-item323-air-compute-capture

.PHONY: test-item323-objc-integration
test-item323-objc-integration:
	python3 -B tests/test_item323_objc_integration.py
	@echo "test-item323-objc-integration: OK (macOS CPU-only production NVMTLDevice.m Objective-C methods executed in strict mode: library load, function, compute PSO, buffer, encoder binding/dispatch, endEncoding, commit refusal/status/errors/callbacks, binding/lifetime/order negatives, no LLVM/air-opt/translator/Vulkan/RADV fallback or GPU submission; real Mesa frontend when MESA_DIR set, deterministic external-frontend double otherwise; strictly offline)"

check-wave18c: test-item323-objc-integration

.PHONY: test-p4-2-objc-errors-caps
test-p4-2-objc-errors-caps:
	python3 -B tests/test_p4_2_objc_errors_caps.py

.PHONY: test-p4-2-gateway-dead-type-reachability
test-p4-2-gateway-dead-type-reachability:
	python3 -B tests/test_p4_2_gateway_dead_type_reachability.py

# ---- Item 324: AIR 2J explicit real Apple AIR acceptance entry + provenance ----
.PHONY: test-item324-air-real-acceptance
test-item324-air-real-acceptance:
	python3 -B tests/test_item324_air_real_acceptance.py
	@echo "test-item324-air-real-acceptance: OK (explicit local real Apple AIR add_one acceptance entry + provenance manifest/container-vs-AIR-bitcode split + negative tests; Apple Metal compiler availability reported honestly as UNAVAILABLE when absent; no hand-authored fixture acceptance, no LLVM/legacy backend, no install, no GPU submission; strictly offline)"

check-wave18c: test-item324-air-real-acceptance

# ---- Item 325: strict native Metal AIR constant VS/PS render pipeline + offline capture ----
.PHONY: test-item325-air-render-capture
test-item325-air-render-capture:
	python3 -B tests/test_item325_air_render_capture.py
	@echo "test-item325-air-render-capture: OK (strict NVSC v2 graphics metadata, pure-C constant VS/PS render pipeline/stage-interface/bindings/lifetime/bounds/order validation with G1 native render package preparation and CP packet-walk gate, Objective-C strict render wiring/order audit, Mesa release/debug parity when MESA_DIR/MESA_BUILD set; strictly offline, pipeline preparation only, no GPU submission)"

check-wave18c: test-item325-air-render-capture

.PHONY: test-item325-objc-integration
test-item325-objc-integration:
	python3 -B tests/test_item325_objc_integration.py
	@echo "test-item325-objc-integration: OK (macOS CPU-only production NVMTLDevice.m Objective-C methods executed in strict mode: library load, VS/PS functions, render PSO, strict host texture, render encoder/bindings/draw/endEncoding, commit refusal/status/errors/callbacks, invalid pass/binding/lifetime/order negatives, no LLVM/air-opt/translator/Vulkan/RADV fallback or GPU submission; real Mesa frontend when MESA_DIR set, deterministic external-frontend double otherwise; strictly offline)"

check-wave18c: test-item325-objc-integration

# ---- Item 326: strict native Metal AIR vertex-buffer VS / constant PS render capture ----
.PHONY: test-item326-air-render-capture
test-item326-air-render-capture:
	python3 -B tests/test_item326_air_render_capture.py
	@echo "test-item326-air-render-capture: OK (strict gateway/decoder vertex_id-indexed float4 vertex-buffer VS + constant PS, NVSC v2 graphics metadata, pure-C render pipeline/capture vertex-buffer ABI/binding/lifetime/bounds/order validation with G1 native render package preparation and CP packet-walk gate, independent CPU reference homogeneous/winding/coverage checks (CPU only, cannot prove GPU pixels), unsupported-semantics/cache-isolation negatives, Objective-C strict render wiring/order audit, Mesa release/debug parity when MESA_DIR/MESA_BUILD set; strictly offline, no GPU submission)"

check-wave18c: test-item326-air-render-capture

.PHONY: test-item326-objc-integration
test-item326-objc-integration:
	python3 -B tests/test_item326_objc_integration.py
	@echo "test-item326-objc-integration: OK (macOS CPU-only production NVMTLDevice.m Objective-C methods executed in strict mode: library load, vertex-buffer VS/PS functions, render PSO, strict host texture and vertex buffer, render encoder/binding/draw/endEncoding, commit refusal/status/errors/callbacks, invalid pass/binding/bounds/lifetime/order negatives, CPU reference only/cannot prove GPU pixels, no LLVM/air-opt/translator/Vulkan/RADV fallback or GPU submission; real Mesa frontend when MESA_DIR set, deterministic external-frontend double otherwise; strictly offline)"

check-wave18c: test-item326-objc-integration

# ---- Item 327: strict native Metal AIR interpolated vertex-color interpolation ----
.PHONY: audit-strict-air-zero-deps
audit-strict-air-zero-deps:
	python3 -B tools/audit_strict_air_zero_deps.py --self-test --format text
	@echo "audit-strict-air-zero-deps: OK (repeatable zero-dependency audit for strict AIR compile/production Native Metal pipeline+command paths: no metal2vulkan/Vulkan-Turnip/libLLVM links, symbols or strict-path source references; shared driver legacy anchors reported honestly and never claimed bundle-wide clean; self-tests reject forbidden link/symbol/string/source samples)"

.PHONY: test-item327-air-render-capture
test-item327-air-render-capture:
	python3 -B tests/test_item327_air_render_capture.py
	@echo "test-item327-air-render-capture: OK (strict decoder/gateway struct return+insertvalue vertex-color VS and perspective-center fragment input PS, interpolated export/interpolation-slot/SPI/binding NVSC v2 metadata, pure-C render pipeline/capture vertex-buffer ABI/interface/bindings/lifetime/bounds/order validation with G1 native render package preparation and CP packet-walk gate, independent CPU barycentric reference comparing decoded VS/PS semantics at multiple interior samples/colors/varying w (CPU only, cannot prove GPU pixels), unsupported-interpolation/interface/bounds/cache-isolation negatives, zero-dependency audit, Mesa release/debug parity when MESA_DIR/MESA_BUILD set; strictly offline, no GPU submission)"

check-wave18c: test-item327-air-render-capture

.PHONY: test-item327-objc-integration
test-item327-objc-integration:
	python3 -B tests/test_item327_objc_integration.py
	@echo "test-item327-objc-integration: OK (macOS CPU-only production NVMTLDevice.m Objective-C methods executed in strict mode: library load, interpolated vertex-color VS/PS functions, render PSO, interface-mismatch PSO refusal, strict host texture and 96-byte vertex buffer, render encoder/binding/draw/endEncoding, commit refusal/status/errors/callbacks, invalid pass/binding/bounds/lifetime/order negatives, CPU barycentric reference only/cannot prove GPU pixels, zero-dependency audit + dlopen/dlsym/spawn/loaded-image isolation proving no LLVM/air-opt/metal2vulkan/Vulkan/Turnip/legacy translator fallback or GPU submission; real Mesa frontend when MESA_DIR set, deterministic external-frontend double otherwise; strictly offline)"

check-wave18c: test-item327-objc-integration
