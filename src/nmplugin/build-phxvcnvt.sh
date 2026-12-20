#!/bin/sh
# Builds libphxvcnvt.dylib, the VideoToolbox decoder plug-in for the VCN stack.
# Usage: build-phxvcnvt.sh [output-path]
set -eu
cd "$(dirname "$0")"
OUT=${1:-libphxvcnvt.dylib}
mkdir -p "$(dirname "$OUT")"
xcrun clang++ -arch x86_64 -dynamiclib -fobjc-arc -O2 -Wall -Wextra -Werror \
  -fvisibility=hidden -Wl,-install_name,@rpath/libphxvcnvt.dylib \
  ${PHXVCNVT_SAN_FLAGS:-} \
  -I.. -I../amd -o "$OUT" \
  phxvcnvt.m phxvcnvt_decoder.mm phxvcnvt_encoder.mm \
  ../vcn/phx_vcn_vt_backend.mm ../vcn/phx_vcn_transport.cpp \
  ../vcn/phx_vcn_userclient_transport.cpp ../vcn/phx_vcn_zerocopy.cpp \
  ../vcn/phx_vt_routing.cpp \
  ../vcn/phx_h264_parser.cpp ../vcn/phx_hevc_parser.cpp \
  ../vcn/phx_h264_decoder.cpp ../vcn/phx_h264_vcn.cpp \
  ../vcn/phx_hevc_decoder.cpp ../vcn/phx_hevc_vcn.cpp \
  ../vcn/phx_vp9_parser.cpp ../vcn/phx_vp9_vcn.cpp ../vcn/phx_vp9_decoder.cpp \
  ../vcn/phx_av1_parser.cpp ../vcn/phx_av1_vcn.cpp ../vcn/phx_av1_decoder.cpp \
  ../vcn/phx_vp9_probs.cpp ../vcn/phx_av1_probs.cpp \
  ../vcn/phx_video_decoder.cpp ../vcn/phx_vcn_session.cpp \
  ../vcn/phx_vcn_enc_session.cpp \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
  -framework Foundation -framework IOSurface -framework VideoToolbox -framework IOKit
echo "built $OUT"
