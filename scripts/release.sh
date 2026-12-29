#!/usr/bin/env bash
# Build a universal (arm64 + x86_64) macOS release of rewindfs and write the
# release artifacts into dist/:
#   dist/rewindfs-v<version>-macos-universal.tar.gz        (contains rewind/rewind)
#   dist/rewindfs-v<version>-macos-universal.tar.gz.sha256
#   dist/rewindfs.rb                                       (rendered Homebrew formula)
#
# Environment overrides:
#   REWIND_REPO_SLUG   GitHub "<owner>/rewindfs" used in the download URL.
#                      Defaults to "<gh api user login>/rewindfs", then to
#                      jeonjw85/rewindfs when gh is unavailable.
#   REWIND_BUILD_DIR   Dedicated universal build directory (default: build-universal).
#   REWIND_MACOS_MIN   Minimum macOS version for the binary (default: 13.0).
#
# The script never publishes anything (it only asks `gh api user` for the default
# owner); publishing is done by the release workflow or by hand with
# `gh release create`.
set -euo pipefail

VERSION="0.3.1"
PROJECT_NAME="rewindfs"
DEFAULT_REPO_SLUG="jeonjw85/rewindfs"
TAR_NAME="${PROJECT_NAME}-v${VERSION}-macos-universal.tar.gz"
# Minimum macOS version baked into the release binary (Ventura, matching the
# Homebrew formula's `depends_on macos: :ventura`). Without this the binary
# inherits the build host's OS version as its minimum.
MACOS_MIN="${REWIND_MACOS_MIN:-13.0}"

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${REWIND_BUILD_DIR:-${REPO_ROOT}/build-universal}"
DIST_DIR="${REPO_ROOT}/dist"
TEMPLATE="${REPO_ROOT}/packaging/rewindfs.rb.tmpl"
FORMULA_OUT="${DIST_DIR}/rewindfs.rb"

log() { printf '[release] %s\n' "$*"; }
die() { printf '[release] error: %s\n' "$*" >&2; exit 1; }

REPO_SLUG=""
if [[ -n "${REWIND_REPO_SLUG:-}" ]]; then
  REPO_SLUG="${REWIND_REPO_SLUG}"
else
  owner=""
  if command -v gh >/dev/null 2>&1; then
    owner="$(gh api user --jq .login 2>/dev/null || true)"
  fi
  if [[ -n "${owner}" ]]; then
    REPO_SLUG="${owner}/${PROJECT_NAME}"
  else
    REPO_SLUG="${DEFAULT_REPO_SLUG}"
    log "gh login unavailable; falling back to ${DEFAULT_REPO_SLUG} (override with REWIND_REPO_SLUG)"
  fi
fi
[[ -n "${REPO_SLUG}" ]] || die "could not determine REPO_SLUG; set REWIND_REPO_SLUG=<owner>/${PROJECT_NAME}"
log "repository: ${REPO_SLUG}"

[[ -f "${TEMPLATE}" ]] || die "formula template not found: ${TEMPLATE}"
[[ "$(uname -s)" == "Darwin" ]] || die "release artifacts are macOS-only (uname -s = $(uname -s))"

# Keep the packaged version in lockstep with the binary's reported version.
HEADER_VERSION="$(sed -n 's/.*kVersion[^"]*"\([^"]*\)".*/\1/p' "${REPO_ROOT}/include/rewind/version.hpp")"
[[ "${HEADER_VERSION}" == "${VERSION}" ]] \
  || die "version mismatch: scripts/release.sh has ${VERSION}, include/rewind/version.hpp has ${HEADER_VERSION:-<missing>}"

# Refuse to publish version-named artifacts from a mismatched release tag.
if [[ -n "${GITHUB_REF_NAME:-}" && "${GITHUB_REF_NAME}" == v* && "${GITHUB_REF_NAME}" != "v${VERSION}" ]]; then
  die "tag mismatch: GITHUB_REF_NAME is ${GITHUB_REF_NAME}, but scripts/release.sh builds v${VERSION}"
fi

for tool in cmake lipo shasum tar; do
  command -v "${tool}" >/dev/null 2>&1 || die "required tool not found: ${tool}"
done

# Always start from a clean slate for the files this script owns.
rm -f "${DIST_DIR}/${TAR_NAME}" "${DIST_DIR}/${TAR_NAME}.sha256" "${FORMULA_OUT}"
mkdir -p "${DIST_DIR}"

# Configure a dedicated universal build directory. Re-passing the architecture
# list on every run keeps an existing cache from silently staying single-arch.
log "configuring ${BUILD_DIR} (Release, arm64;x86_64, min macOS ${MACOS_MIN})"
cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET="${MACOS_MIN}" >/dev/null

log "building rewind"
cmake --build "${BUILD_DIR}" --target rewind --config Release >/dev/null

BIN="${BUILD_DIR}/rewind"
[[ -x "${BIN}" ]] || die "built binary not found: ${BIN}"

# `lipo -archs` prints only the architecture list (e.g. "x86_64 arm64"), so
# paths or file names containing an arch name cannot cause a false pass.
ARCHS="$(lipo -archs "${BIN}")"
log "lipo -archs: ${ARCHS}"
for want in arm64 x86_64; do
  case " ${ARCHS} " in
    *" ${want} "*) ;;
    *) die "binary is missing the ${want} architecture (lipo -archs: ${ARCHS})" ;;
  esac
done

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/rewindfs-release.XXXXXX")"
cleanup() { rm -rf "${STAGE}"; }
trap cleanup EXIT

mkdir -p "${STAGE}/rewind"
cp "${BIN}" "${STAGE}/rewind/rewind"
chmod 755 "${STAGE}/rewind/rewind"

log "packaging ${TAR_NAME}"
COPYFILE_DISABLE=1 tar --no-mac-metadata -czf "${DIST_DIR}/${TAR_NAME}" -C "${STAGE}" rewind

(
  cd "${DIST_DIR}"
  shasum -a 256 "${TAR_NAME}" > "${TAR_NAME}.sha256"
)
SHA256="$(awk '{print $1}' "${DIST_DIR}/${TAR_NAME}.sha256")"
[[ -n "${SHA256}" ]] || die "failed to compute sha256 for ${TAR_NAME}"

URL="https://github.com/${REPO_SLUG}/releases/download/v${VERSION}/${TAR_NAME}"
sed -e "s|__URL__|${URL}|g" \
    -e "s|__SHA256__|${SHA256}|g" \
    -e "s|__VERSION__|${VERSION}|g" \
    "${TEMPLATE}" > "${FORMULA_OUT}"
if grep -q '__[A-Z0-9_]*__' "${FORMULA_OUT}"; then
  die "unresolved placeholder left in ${FORMULA_OUT}"
fi

log "done:"
printf '  %s\n' "${DIST_DIR}/${TAR_NAME}" "${DIST_DIR}/${TAR_NAME}.sha256" "${FORMULA_OUT}"
printf '  sha256: %s\n' "${SHA256}"
printf '  url:    %s\n' "${URL}"
