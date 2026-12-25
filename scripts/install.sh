#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# NullArc auditable release bootstrap (download, verify, extract, dry-run).
#
# Inspect this script before running it:
#   curl -fsSL https://raw.githubusercontent.com/AgnoyZ/nullarc/main/scripts/install.sh -o nullarc-install.sh
#   less nullarc-install.sh
#   bash nullarc-install.sh            # download + verify SHA256SUMS.txt + dry-run setup
#   bash nullarc-install.sh --menu     # download + verify + launch the interactive menu
#
# Safety guarantees:
#   - Never mutates EFI, /Library, /System, NVRAM, or AuxKC.
#   - Never auto-applies `--apply`; only runs read-only `preflight` / `setup --dry-run`.
#   - Verifies every file listed in SHA256SUMS.txt with `shasum -a 256 -c` and
#     refuses to extract on any checksum failure (fail-closed).
#   - Cleans up partial downloads on error.
#
# Offline test hooks: NULLARC_API_URL, NULLARC_DOWNLOAD_BASE_URL,
# NULLARC_LOCAL_FIXTURE_DIR (no network access when set).
set -euo pipefail

REPO_SLUG="AgnoyZ/nullarc"
DEFAULT_API_URL="https://api.github.com/repos/${REPO_SLUG}/releases/latest"
DEFAULT_DOWNLOAD_BASE="https://github.com/${REPO_SLUG}/releases/download"

VERSION=""
DEST=""
MODE_MENU=0
SKIP_RUN=0

usage() {
    cat <<'EOF'
Usage: bash scripts/install.sh [options]

Download a NullArc GitHub Release archive, verify SHA256SUMS.txt strictly,
extract it, and run the read-only preflight + setup --dry-run workflow.

Options:
  --version <vX.Y.Z>   Release tag to fetch (default: latest GitHub Release)
  --dest <dir>         Destination directory (default: /tmp/nullarc-bootstrap-<version>)
  --menu               Launch the interactive `nullarc-ctl menu` after verification
  --dry-run-only       Safe default: only run read-only preflight / setup --dry-run
  --skip-run           Download, verify, and extract only (do not launch setup)
  -h, --help           Show this help

This script never runs `sudo --apply`. Review the dry-run plan first, then run
the exact `--apply` command it prints.
EOF
}

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --version)
            [ "$#" -ge 2 ] || die "--version requires a value"
            VERSION="$2"
            shift 2
            ;;
        --version=*)
            VERSION="${1#*=}"
            shift
            ;;
        --dest)
            [ "$#" -ge 2 ] || die "--dest requires a value"
            DEST="$2"
            shift 2
            ;;
        --dest=*)
            DEST="${1#*=}"
            shift
            ;;
        --menu)
            MODE_MENU=1
            shift
            ;;
        --dry-run-only)
            # Default safe behavior; accepted explicitly for readability.
            shift
            ;;
        --skip-run)
            SKIP_RUN=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown option: $1 (try --help)"
            ;;
    esac
done

validate_version() {
    local v="$1"
    if ! [[ "$v" =~ ^v[0-9]+\.[0-9]+\.[0-9]+([-.][A-Za-z0-9.]+)?$ ]]; then
        die "invalid release version tag: $v (expected e.g. v0.13.0)"
    fi
}

fetch_text() {
    local url="$1"
    case "$url" in
        file://*) cat "${url#file://}" ;;
        /*) cat "$url" ;;
        *) curl -fsSL --retry 2 "$url" ;;
    esac
}

resolve_version() {
    if [ -n "$VERSION" ]; then
        validate_version "$VERSION"
        return
    fi
    local api_url="${NULLARC_API_URL:-}"
    if [ -z "$api_url" ] && [ -n "${NULLARC_LOCAL_FIXTURE_DIR:-}" ]; then
        local fixture="${NULLARC_LOCAL_FIXTURE_DIR}"
        if [ -f "$fixture/tag_name" ]; then
            VERSION="$(tr -d '[:space:]' < "$fixture/tag_name")"
        elif [ -f "$fixture/LATEST_VERSION" ]; then
            VERSION="$(tr -d '[:space:]' < "$fixture/LATEST_VERSION")"
        else
            die "NULLARC_LOCAL_FIXTURE_DIR has no tag_name or LATEST_VERSION and --version was not given"
        fi
    else
        api_url="${api_url:-$DEFAULT_API_URL}"
        local body
        body="$(fetch_text "$api_url")" || die "failed to query release API: $api_url"
        VERSION="$(printf '%s\n' "$body" | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1)"
        [ -n "$VERSION" ] || die "could not parse tag_name from release API response"
    fi
    validate_version "$VERSION"
}

CLEANUP_DIR=""
cleanup_partials() {
    if [ -n "$CLEANUP_DIR" ] && [ -d "$CLEANUP_DIR" ]; then
        rm -f "$CLEANUP_DIR"/*.part 2>/dev/null || true
    fi
}
trap cleanup_partials EXIT

fetch_to() {
    local url="$1" out="$2" asset="$3"
    local tmp="${out}.part"
    rm -f "$tmp"
    if [ -n "${NULLARC_LOCAL_FIXTURE_DIR:-}" ]; then
        local fixture="${NULLARC_LOCAL_FIXTURE_DIR}"
        local src=""
        if [ -f "$fixture/$VERSION/$asset" ]; then
            src="$fixture/$VERSION/$asset"
        elif [ -f "$fixture/$asset" ]; then
            src="$fixture/$asset"
        else
            die "fixture is missing required asset: $asset"
        fi
        cp "$src" "$tmp" || die "failed to copy fixture asset: $asset"
    else
        case "$url" in
            file://*) cp "${url#file://}" "$tmp" || die "failed to copy $url" ;;
            /*) cp "$url" "$tmp" || die "failed to copy $url" ;;
            *) curl -fsSL --retry 2 -o "$tmp" "$url" || die "failed to download $url" ;;
        esac
    fi
    mv "$tmp" "$out"
}

resolve_version
[ -n "$VERSION" ] || die "could not determine release version"

ARCHIVE="nullarc-${VERSION}-macos26-x86_64.tar.gz"
if [ -z "$DEST" ]; then
    DEST="/tmp/nullarc-bootstrap-${VERSION}"
fi
CLEANUP_DIR="$DEST"
mkdir -p "$DEST"
rm -f "$DEST/SHA256SUMS.txt" "$DEST/$ARCHIVE"

BASE="${NULLARC_DOWNLOAD_BASE_URL:-$DEFAULT_DOWNLOAD_BASE}"
SUMS_URL="${BASE}/${VERSION}/SHA256SUMS.txt"

echo "==> Downloading NullArc ${VERSION} release metadata"
fetch_to "$SUMS_URL" "$DEST/SHA256SUMS.txt" "SHA256SUMS.txt"
[ -s "$DEST/SHA256SUMS.txt" ] || die "SHA256SUMS.txt is empty"

if ! grep -q "  ${ARCHIVE}\$" "$DEST/SHA256SUMS.txt"; then
    die "SHA256SUMS.txt does not list ${ARCHIVE}"
fi

echo "==> Downloading release files listed in SHA256SUMS.txt"
while IFS= read -r line || [ -n "$line" ]; do
    [ -n "$line" ] || continue
    case "$line" in
        \#*) continue ;;
    esac
    fname="$(printf '%s\n' "$line" | awk '{print $2}')"
    [ -n "$fname" ] || continue
    fname="${fname#\*}"
    case "$fname" in
        */*|..|.|"") die "unsafe filename in SHA256SUMS.txt: $fname" ;;
    esac
    if [ ! -f "$DEST/$fname" ]; then
        fetch_to "${BASE}/${VERSION}/${fname}" "$DEST/$fname" "$fname"
    fi
done < "$DEST/SHA256SUMS.txt"

echo "==> Verifying SHA-256 checksums (fail-closed)"
if ! ( cd "$DEST" && shasum -a 256 -c SHA256SUMS.txt ); then
    die "SHA-256 verification FAILED for ${VERSION}; refusing to extract"
fi

echo "==> Extracting ${ARCHIVE}"
tar -xzf "$DEST/$ARCHIVE" -C "$DEST" || die "failed to extract ${ARCHIVE}"
REL_ROOT="$DEST/nullarc-${VERSION}-macos26-x86_64"
if [ ! -d "$REL_ROOT" ]; then
    die "extracted archive is missing expected top-level directory: $REL_ROOT"
fi
echo "==> Verified and extracted to: $REL_ROOT"

if [ "$SKIP_RUN" = "1" ]; then
    echo "Skipping execution (--skip-run). Next steps:"
    if [ -x "$REL_ROOT/nullarc-ctl" ]; then
        echo "  \"$REL_ROOT/nullarc-ctl\" preflight --release-dir \"$REL_ROOT\""
        echo "  \"$REL_ROOT/nullarc-ctl\" setup --release-dir \"$REL_ROOT\" --dry-run"
        echo "  sudo \"$REL_ROOT/nullarc-ctl\" setup --release-dir \"$REL_ROOT\" --apply"
    else
        echo "  git clone https://github.com/${REPO_SLUG}.git && cd nullarc"
        echo "  sudo tools/nullarc-ctl setup --release-dir \"$REL_ROOT\" --dry-run"
    fi
    exit 0
fi

if [ -x "$REL_ROOT/nullarc-ctl" ]; then
    if [ "$MODE_MENU" = "1" ]; then
        exec "$REL_ROOT/nullarc-ctl" menu --release-dir "$REL_ROOT"
    fi
    echo "==> Running read-only preflight"
    "$REL_ROOT/nullarc-ctl" preflight --release-dir "$REL_ROOT" || true
    echo
    echo "==> Running guided setup --dry-run (zero disk mutations)"
    "$REL_ROOT/nullarc-ctl" setup --release-dir "$REL_ROOT" --dry-run
    echo
    echo "Dry-run complete. Review the plan above, then apply with:"
    echo "  sudo \"$REL_ROOT/nullarc-ctl\" setup --release-dir \"$REL_ROOT\" --apply"
    exit 0
fi

echo
echo "This release archive does not bundle the self-contained nullarc-ctl CLI"
echo "(v0.13.0 or older). The archive was downloaded, verified, and extracted."
echo "Next steps from a NullArc repository checkout:"
echo "  git clone https://github.com/${REPO_SLUG}.git"
echo "  cd nullarc"
echo "  sudo tools/nullarc-ctl setup --release-dir \"$REL_ROOT\" --dry-run"
echo "  sudo tools/nullarc-ctl setup --release-dir \"$REL_ROOT\" --apply"
exit 0
