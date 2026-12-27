#!/usr/bin/env bash
# Install the rewind CLI from a GitHub release.
#
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/jeonjw85/rewindfs/main/scripts/install.sh | bash
#   scripts/install.sh [--help]
#
# Environment overrides:
#   REWIND_VERSION      Release version to install (default: 0.3.0).
#   REWIND_INSTALL_DIR  Target directory (default: /usr/local/bin, falling back
#                       to $HOME/.local/bin when the directory is not writable).
set -euo pipefail

REPO_SLUG="jeonjw85/rewindfs"
VERSION="${REWIND_VERSION:-0.3.0}"
DEFAULT_INSTALL_DIR="/usr/local/bin"
FALLBACK_INSTALL_DIR="${HOME}/.local/bin"

usage() {
  cat <<'EOF'
Install the rewind CLI from a GitHub release (macOS universal or Linux x64).

Usage:
  scripts/install.sh [--help]

Environment:
  REWIND_VERSION      Release version to install (default: 0.3.0)
  REWIND_INSTALL_DIR  Directory to install into
                      (default: /usr/local/bin, falls back to ~/.local/bin
                      when not writable)

The script downloads rewindfs-v<version>-macos-universal.tar.gz (macOS) or
rewindfs-v<version>-linux-x64.tar.gz (Linux x64) and its .sha256 checksum
from GitHub Releases, verifies the checksum, and installs the `rewind` binary.
EOF
}

die() { printf 'rewindfs-install: error: %s\n' "$*" >&2; exit 1; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    -h|--help)
      usage
      exit 0
      ;;
    *)
      usage >&2
      die "unknown argument: $1"
      ;;
  esac
done

OS="$(uname -s)"
case "${OS}" in
  Darwin)
    TAR_NAME="rewindfs-v${VERSION}-macos-universal.tar.gz"
    ;;
  Linux)
    ARCH="$(uname -m)"
    case "${ARCH}" in
      x86_64|amd64)
        TAR_NAME="rewindfs-v${VERSION}-linux-x64.tar.gz"
        ;;
      *)
        die "unsupported Linux architecture: ${ARCH} (prebuilt binaries are x64 only)"
        ;;
    esac
    ;;
  *)
    die "unsupported OS: ${OS} (prebuilt binaries are available for macOS and Linux x64)"
    ;;
esac

for tool in curl tar; do
  command -v "${tool}" >/dev/null 2>&1 || die "required tool not found: ${tool}"
done
if command -v shasum >/dev/null 2>&1; then
  CHECK_CMD=(shasum -a 256 -c)
elif command -v sha256sum >/dev/null 2>&1; then
  CHECK_CMD=(sha256sum -c)
else
  die "required tool not found: shasum or sha256sum"
fi

BASE_URL="https://github.com/${REPO_SLUG}/releases/download/v${VERSION}"

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/rewindfs-install.XXXXXX")"
cleanup() { rm -rf "${WORK_DIR}"; }
trap cleanup EXIT

printf 'Downloading %s ...\n' "${TAR_NAME}"
curl -fsSL "${BASE_URL}/${TAR_NAME}" -o "${WORK_DIR}/${TAR_NAME}" \
  || die "download failed: ${BASE_URL}/${TAR_NAME}"
curl -fsSL "${BASE_URL}/${TAR_NAME}.sha256" -o "${WORK_DIR}/${TAR_NAME}.sha256" \
  || die "checksum download failed: ${BASE_URL}/${TAR_NAME}.sha256"

printf 'Verifying sha256 ...\n'
(
  cd "${WORK_DIR}"
  "${CHECK_CMD[@]}" "${TAR_NAME}.sha256"
) || die "checksum verification failed for ${TAR_NAME}"

tar -xzf "${WORK_DIR}/${TAR_NAME}" -C "${WORK_DIR}"
[[ -f "${WORK_DIR}/rewind/rewind" ]] || die "archive did not contain rewind/rewind"

DEST="${REWIND_INSTALL_DIR:-${DEFAULT_INSTALL_DIR}}"
if ! mkdir -p "${DEST}" 2>/dev/null || [[ ! -w "${DEST}" ]]; then
  if [[ -n "${REWIND_INSTALL_DIR:-}" ]]; then
    printf 'rewindfs-install: %s is not writable; falling back to %s\n' "${DEST}" "${FALLBACK_INSTALL_DIR}" >&2
  else
    printf 'rewindfs-install: %s is not writable; installing to %s instead\n' "${DEST}" "${FALLBACK_INSTALL_DIR}" >&2
  fi
  DEST="${FALLBACK_INSTALL_DIR}"
  mkdir -p "${DEST}" || die "cannot create install directory: ${DEST}"
  [[ -w "${DEST}" ]] || die "install directory is not writable: ${DEST}"
fi

cp "${WORK_DIR}/rewind/rewind" "${DEST}/rewind"
chmod 0755 "${DEST}/rewind"

printf 'Installed rewind to %s\n' "${DEST}/rewind"
"${DEST}/rewind" --version

case ":${PATH}:" in
  *":${DEST}:"*) ;;
  *)
    printf '\nNote: %s is not on your PATH. Add it with:\n' "${DEST}"
    printf '  export PATH="%s:$PATH"\n' "${DEST}"
    ;;
esac
