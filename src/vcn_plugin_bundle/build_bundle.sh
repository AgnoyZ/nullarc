#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Builds the standalone CoreMedia VideoToolbox plug-in bundle:
#   PhxVcnVideoDecoder.bundle  (5 clear decoders + H.264/HEVC hardware encoders)
#
# 100% offline staging build — writes ONLY into the requested output directory (never touches
# /Library/Video/Plug-Ins, NMTrustList, AuxKC, or any live system location).
#
# Usage:
#   src/vcn_plugin_bundle/build_bundle.sh [options]
#
# Options:
#   --out-dir <dir>       Output parent directory (default: build/vcn_plugin_bundle)
#   --rating <int>        VTRating in Info.plist (default: 1100)
#   --enable-vp09         Include opt-in experimental vp09 CMClassImplementations entry
#   --sign-identity <id>  codesign identity (default: "-" ad-hoc)
#   --no-sign             Skip codesign step
#   --help                Show this message
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

OUT_DIR="$REPO_ROOT/build/vcn_plugin_bundle"
VT_RATING="1100"
ENABLE_VP09="0"
SIGN_IDENTITY="-"
DO_SIGN="1"

while [ $# -gt 0 ]; do
    case "$1" in
        --out-dir)
            OUT_DIR="$2"
            shift 2
            ;;
        --rating)
            VT_RATING="$2"
            shift 2
            ;;
        --enable-vp09)
            ENABLE_VP09="1"
            shift
            ;;
        --sign-identity)
            SIGN_IDENTITY="$2"
            shift 2
            ;;
        --no-sign)
            DO_SIGN="0"
            shift
            ;;
        --help|-h)
            sed -n '1,24p' "$0"
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

case "$VT_RATING" in
    ''|*[!0-9]*)
        echo "ERROR: --rating must be a positive integer (got '$VT_RATING')" >&2
        exit 2
        ;;
esac

# Refuse writing directly into live system plug-in directories from this offline build script.
case "$OUT_DIR" in
    /Library/Video/Plug-Ins*|/System/Library/Video/Plug-Ins*)
        echo "ERROR: refusing to build directly into live system directory: $OUT_DIR" >&2
        exit 2
        ;;
esac

BUNDLE_NAME="PhxVcnVideoDecoder"
BUNDLE_ID="org.nullarc.PhxVcnVideoDecoder"
BUNDLE_SHORT_VER="0.4.0"
BUNDLE_VER="1"

BUNDLE_DIR="$OUT_DIR/${BUNDLE_NAME}.bundle"
CONTENTS_DIR="$BUNDLE_DIR/Contents"
MACOS_DIR="$CONTENTS_DIR/MacOS"
BIN_PATH="$MACOS_DIR/$BUNDLE_NAME"
PLIST_PATH="$CONTENTS_DIR/Info.plist"

rm -rf "$BUNDLE_DIR"
mkdir -p "$MACOS_DIR"

# Compile thin Mach-O MH_BUNDLE shim (x86_64) delegating to /Library/GPUBundles/nvmtl/libphxvcnvt.dylib.
xcrun clang -arch x86_64 -bundle -O2 -Wall -Wextra -Werror \
    -fvisibility=hidden \
    -I"$REPO_ROOT/src" \
    -DPHX_VCN_PLUGIN_DEFAULT_RATING="$VT_RATING" \
    -o "$BIN_PATH" \
    "$SCRIPT_DIR/phx_vcn_cm_plugin.c" \
    -framework CoreFoundation -framework VideoToolbox

# Render Info.plist from Info.plist.in using stdlib Python (zero shell-quoting drift).
python3 - "$SCRIPT_DIR/Info.plist.in" "$PLIST_PATH" \
    "$BUNDLE_NAME" "$BUNDLE_ID" "$BUNDLE_SHORT_VER" "$BUNDLE_VER" \
    "$VT_RATING" "$ENABLE_VP09" <<'PY'
import pathlib, sys

src, dst, name, bid, short_ver, ver, rating, enable_vp09 = sys.argv[1:9]
text = pathlib.Path(src).read_text(encoding="utf-8")

vp09_block = ""
if enable_vp09 == "1":
    vp09_block = f"""\t\t<dict>
\t\t\t<key>CMClassID</key>
\t\t\t<string>com.apple.videotoolbox.videodecoder</string>
\t\t\t<key>CMClassImplementationID</key>
\t\t\t<string>org.nullarc.phxvcnvt.plugin.vp09</string>
\t\t\t<key>CMClassImplementationName</key>
\t\t\t<string>NullArc VCN 4.0.2 VP9 (vp09) Decoder (Experimental)</string>
\t\t\t<key>CMClassImplementationVersion</key>
\t\t\t<integer>1</integer>
\t\t\t<key>CMCopyright</key>
\t\t\t<string>Copyright (c) 2026 NullArc Contributors</string>
\t\t\t<key>CMExecutableArchitectures</key>
\t\t\t<array>
\t\t\t\t<string>x86_64</string>
\t\t\t</array>
\t\t\t<key>CMFactoryFunction</key>
\t\t\t<string>PhxVcnVideoDecoder_CreateInstance</string>
\t\t\t<key>CMManufacturer</key>
\t\t\t<string>NullArc</string>
\t\t\t<key>CMMatchingInfo</key>
\t\t\t<dict>
\t\t\t\t<key>VTCodecType</key>
\t\t\t\t<string>vp09</string>
\t\t\t\t<key>VTIsHardwareAccelerated</key>
\t\t\t\t<true/>
\t\t\t\t<key>VTRating</key>
\t\t\t\t<integer>{rating}</integer>
\t\t\t</dict>
\t\t</dict>"""

rendered = (
    text.replace("@BUNDLE_EXECUTABLE@", name)
        .replace("@BUNDLE_IDENTIFIER@", bid)
        .replace("@BUNDLE_NAME@", name)
        .replace("@BUNDLE_SHORT_VERSION@", short_ver)
        .replace("@BUNDLE_VERSION@", ver)
        .replace("@VT_RATING@", rating)
        .replace("@OPTIONAL_VP09_ENTRY@\n", (vp09_block + "\n") if vp09_block else "")
)
pathlib.Path(dst).write_text(rendered, encoding="utf-8")
PY

plutil -lint "$PLIST_PATH" >/dev/null

if [ "$DO_SIGN" = "1" ]; then
    codesign --force --sign "$SIGN_IDENTITY" --identifier "$BUNDLE_ID" "$BUNDLE_DIR"
    codesign --verify --deep --strict "$BUNDLE_DIR"
fi

echo "built $BUNDLE_DIR (rating=$VT_RATING vp09=$ENABLE_VP09 signed=$DO_SIGN)"
