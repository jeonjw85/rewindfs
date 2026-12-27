#!/usr/bin/env bash
# 30-second rewindfs demo, also usable as the source for an asciinema / GIF
# recording:
#   asciinema rec demo.cast -c "scripts/demo.sh"
#
# Scenario 1: a failed migration rolled back automatically by `run --rollback`.
# Scenario 2: an accidentally deleted folder restored from a pinned snapshot.
#
# Environment:
#   REWIND_BIN  Path to the rewind binary. Relative paths are resolved against
#               the repository root (default: build/rewind).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REWIND_BIN="${REWIND_BIN:-build/rewind}"
if [[ "${REWIND_BIN}" != /* ]]; then
  REWIND_BIN="${REPO_ROOT}/${REWIND_BIN}"
fi
if [[ ! -x "${REWIND_BIN}" ]]; then
  printf 'demo.sh: rewind binary not found or not executable: %s\n' "${REWIND_BIN}" >&2
  printf 'Build it first: cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build\n' >&2
  exit 1
fi

if [[ -t 1 ]]; then
  BOLD=$'\033[1m'
  DIM=$'\033[2m'
  RESET=$'\033[0m'
else
  BOLD=""
  DIM=""
  RESET=""
fi

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/rewindfs-demo.XXXXXX")"
cleanup() { rm -rf "${WORK_DIR}"; }
trap cleanup EXIT

PROJECT="${WORK_DIR}/project"
LOG_B="${WORK_DIR}/scenario-b.log"
LOG_A="${WORK_DIR}/scenario-a.log"

heading() { printf '\n%s== %s ==%s\n' "${BOLD}" "$*" "${RESET}"; }
say() { printf '%s%s%s\n' "${DIM}" "$*" "${RESET}"; }
show_cmd() { printf '%s$ %s%s\n' "${DIM}" "$*" "${RESET}"; }
fail() { printf '\ndemo.sh: FAIL: %s\n' "$*" >&2; exit 1; }
check() {
  local description="$1"
  shift
  if "$@"; then
    printf '  check ok: %s\n' "${description}"
  else
    fail "${description}"
  fi
}

mkdir -p "${PROJECT}/src"
cd "${PROJECT}"

cat > app.txt <<'EOF'
service: billing
schema: 1
EOF
cat > src/app.txt <<'EOF'
def handler():
    return "v1"
EOF
cp app.txt "${WORK_DIR}/app.txt.expected"
cp src/app.txt "${WORK_DIR}/src-app.txt.expected"

heading "rewindfs demo — a time machine for any folder on APFS"
show_cmd "rewind --version"
"${REWIND_BIN}" --version

# ---------------------------------------------------------------- Scenario 1
heading "1) Failed migration: run --rollback restores the folder automatically"
show_cmd "rewind init ."
"${REWIND_BIN}" init .

show_cmd "cat app.txt"
cat app.txt

say ""
say "Now run a migration that half-writes app.txt and then fails (exit 1):"
show_cmd "rewind run --rollback -- sh -c 'echo broken > app.txt; exit 1'"
set +e
"${REWIND_BIN}" run --rollback -- sh -c 'echo broken > app.txt; exit 1' 2>&1 | tee "${LOG_B}"
RUN_STATUS="${PIPESTATUS[0]}"
set -e

show_cmd "cat app.txt   # after rollback"
cat app.txt

check "run passes the child exit code through (1)" test "${RUN_STATUS}" -eq 1
check "run --rollback printed 'rolled back to'" grep -q 'rolled back to' "${LOG_B}"
check "app.txt is back to its original content" cmp -s app.txt "${WORK_DIR}/app.txt.expected"

# ---------------------------------------------------------------- Scenario 2
heading "2) Deleted folder: restore a pinned snapshot with --path"
show_cmd "rewind snap --pin stable"
"${REWIND_BIN}" snap --pin stable

say ""
say "Oops — the whole src/ folder is deleted:"
show_cmd "rm -rf src"
rm -rf src
check "src/ is really gone" test ! -e src

say ""
say "Bring back just src/ from the pinned snapshot:"
show_cmd "rewind restore stable --path src"
"${REWIND_BIN}" restore stable --path src 2>&1 | tee "${LOG_A}"

show_cmd "cat src/app.txt   # restored"
cat src/app.txt

check "restore printed 'restored '" grep -q 'restored ' "${LOG_A}"
check "src/app.txt exists again" test -f src/app.txt
check "src/app.txt content matches the snapshot" cmp -s src/app.txt "${WORK_DIR}/src-app.txt.expected"

heading "Done — both scenarios verified"
printf 'Tip: `rewind watch` snapshots on every change, and `rewind undo` toggles the last restore.\n'
