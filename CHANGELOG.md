# Changelog

All notable changes to rewindfs are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.3.1] - 2026-12-29

Review fixes for the Linux backend and release packaging.

### Fixed

- Linux watcher rebuilds the whole inotify watch table on queue overflow (closes the old fd and rescans the tree) instead of leaving watches stale, and exits with an error if the watched root is deleted or moved instead of polling a dead fd forever.
- Linux x64 release binaries are now built in an Ubuntu 20.04 container with static libstdc++/libgcc, giving a glibc 2.31 baseline (Ubuntu 20.04+, Debian 11+) instead of inheriting the latest `ubuntu-latest` glibc/libstdc++ floor. Release jobs for Windows and Linux also verify the tag matches `include/rewind/version.hpp`.
- `platform_linux.cpp`: fixed a double-close in the copy fallback, guarded zero-length writes against infinite loops, retried changed xattr size queries (`ERANGE`), surface `user.*` xattr copy failures instead of dropping them silently, and preserve symlink timestamps.
- CMake suppresses Clang 18+ `-Wmissing-designated-field-initializers` under `-Werror` (probed per compiler) so documented Clang builds keep working.
- Tests: added a Linux symlink mtime/target preservation test and made the non-reflink rejection test probe `/tmp` and `/dev/shm` instead of silently skipping when `/tmp` supports reflinks.
- Docs: clarified Linux runtime dependency (glibc 2.31+), xattr/symlink preservation wording, watcher root-loss behavior, and the demo heading.

## [0.3.0] - 2026-12-28

Linux support (`FICLONE` reflinks + `inotify`).

### Added

- Linux backend for `rewindfs::platform`: per-file `FICLONE` reflinks for all file sizes (no 4 KiB alignment restriction; smaller and unaligned files clone natively, with a byte-copy fallback), recursive directory cloning, explicit metadata copy (mode, xattrs, atime/mtime) after each clone, FIFO recreation, symlink preservation, `flock` locking, `statvfs` free-space queries, atomic writes/renames and temp directories. `init` probes the volume and refuses filesystems without reflink support (such as ext4) with a message pointing at btrfs/XFS.
- Linux watcher (`inotify` + debounce) for `rewind watch`: recursive per-directory watches with dynamic add/remove on directory create/delete/rename, queue overflow treated as dirty, graceful SIGINT/SIGTERM shutdown and deletion hints. `FICLONE` does not modify source files, so no clone-source watermark filter is needed.
- `tests/test_linux.cpp` (small/unaligned `FICLONE` and non-reflink rejection), portable fsops test helpers for Linux stat/xattr APIs, and a watcher test that verifies a newly created subdirectory is watched.
- `linux` CI job: builds with GCC and runs the full suite with `TMPDIR` on an XFS loop volume.
- Linux x64 release artifact `rewindfs-<tag>-linux-x64.tar.gz` (and `.sha256`) uploaded by the release workflow; `scripts/install.sh` now supports Linux x64 as well as macOS.

### Limitations (Linux)

- Requires a reflink-capable filesystem such as XFS or btrfs; ext4 is rejected by `init`.
- `FICLONE` is per file and has no directory clone, so snapshot time scales with file count; metadata is copied explicitly after cloning.
- `watch` uses one inotify watch per directory and is bounded by `/proc/sys/fs/inotify/max_user_watches`.
- FIFOs are recreated; sockets and device nodes are skipped.

## [0.2.1] - 2026-12-28

Review fixes for the Windows backend.

### Fixed

- Windows `--path` validation normalizes `\\` to `/` and rejects drive-qualified, UNC, root-relative and `.rewind` spellings, so a restore path cannot escape the repository.
- Full-folder restore pairs case-variant names (e.g. `Report.txt` vs `report.txt`) as one swap on case-insensitive volumes instead of moving the restored entry back to trash.
- Windows junctions and directory symlinks are detected as links everywhere (path safety, snapshot clone, restore, removal). Links are preserved via reparse-point copy, directory symlinks keep `SYMBOLIC_LINK_FLAG_DIRECTORY`, and `has_symlink_component` rejects linked ancestors including junctions.
- Windows directory metadata (timestamps/attributes) is applied with `FILE_FLAG_BACKUP_SEMANTICS` and checked results; read-only destination files can be replaced by `restore`, `restore --path` and atomic writes.
- Windows watcher uses overlapped `ReadDirectoryChangesW` with event-based shutdown (no cancel-before-issue hang), a process-lifetime stop flag, and treats buffer-overflow (`bytes == 0`) notifications as dirty instead of dropping them.
- UTF-8 process code page manifest on Windows (`activeCodePage=UTF-8`, `longPathAware`) so Korean/non-ASCII arguments, paths, messages and JSON roundtrip correctly.
- Benchmark overwrite-space measurement flushes again (`platform::sync_file`); clone fallback no longer treats `ERROR_INVALID_PARAMETER` as unsupported.
- Tests: Windows regression tests for path traversal, case-only restore, junctions, directory symlinks, Unicode CLI roundtrip, directory timestamps, read-only restore and NTFS rejection; the read-only removal check now actually removes the file; portable case-variant restore test on macOS.
- Docs: CI/release job descriptions in README updated for the Windows job, stale v0.1 wording and `docs/` paths removed, and the `--check-ci` entry dropped from the 0.2.0 notes (it shipped in 0.1.0).

## [0.2.0] - 2026-12-28

Windows support (ReFS) and a platform boundary for copy-on-write snapshot backends.

### Added

- Windows backend for `rewindfs::platform`: ReFS block cloning (`FSCTL_DUPLICATE_EXTENTS_TO_FILE`) for files whose size is a multiple of 4 KiB, byte-copy fallback for smaller or unaligned files, recursive directory cloning with symlink support, `MoveFileExW`-based atomic writes and renames, `LockFileEx` locking, `GetDiskFreeSpaceExW` free-space queries, Windows temp directories. `init` probes the volume and refuses plain NTFS with a message pointing at ReFS / Dev Drive.
- Windows watcher (`ReadDirectoryChangesW` + debounce) for `rewind watch`, including deletion hints and graceful Ctrl+C / Ctrl+Break shutdown. Clone-source watermark filtering is macOS-only; Windows copies/clones do not modify source files.
- Windows `rewind run` via `CreateProcessW`: argument quoting per MSVC rules, std-handle inheritance, Ctrl+C mapped to exit code 130, same snapshot/meta/rollback behavior as macOS.
- Windows test helpers (`run_cli` / `spawn_cli` / `pump` / `stop_cli`) and `tests/test_windows.cpp` (filtered clone, restore, `run --rollback`, gc, forget).
- `windows` CI job: builds with MSVC (`/W4 /utf-8 /permissive- /WX`) and runs the test suite with its temp directory on a ReFS VHD.
- `platform::FileLock`, `platform::free_bytes`, `platform::make_temp_dir`, `platform::set_mode`; store, diff and bench now use the platform boundary instead of POSIX APIs.

### Changed

- `fsops::clonefile_supported` renamed to `fsops::clone_supported` (platform-neutral probe); `atomic_write_file` takes an `unsigned` mode.
- `src/watch.cpp` split into `watch_common.cpp` (debounce), `watch_mac.cpp` (FSEvents) and `watch_win.cpp` (ReadDirectoryChangesW).

### Limitations (Windows)

- Requires a ReFS volume (Dev Drive or ReFS-formatted volume); plain NTFS is rejected by `init`.
- Files smaller than or unaligned to 4 KiB are copied rather than block-cloned, so snapshots of many small files are slower and cost more space than on APFS.
- Open file handles block directory renames on Windows: stop writers before restoring.
- Windows x64 binaries are attached to GitHub Releases as `rewindfs-v<version>-windows-x64.zip` (`rewind.exe`); no installer yet. The POSIX-only test suites (fsops, store, run) are compiled only on macOS/Unix for now.

## [0.1.0] - 2026-12-27

First public release. macOS 13+ (Ventura or later) on APFS; universal binary (`arm64` + `x86_64`).

### Added

- `rewind init` — creates `.rewind/` inside a folder, writes a default `.rewindignore`, adds `.rewind/` to `.gitignore` in git repositories, and takes the first snapshot.
- `rewind snap [-m MSG] [--pin NAME] [--force]` — instant copy-on-write snapshot of the folder via APFS `clonefile`; named pins are protected from garbage collection.
- `rewind log [-n N] [--stat] [--json]` — list snapshots newest first with optional change counts and JSON output.
- `rewind diff A [B] [--json]` — compare two snapshots, or a snapshot against the live folder.
- `rewind restore (SNAP | --last) [--path REL] [--dry-run]` — restore the whole folder or a single file/directory subtree. Saves a `pre-restore` snapshot first, so every restore is undoable.
- `rewind undo` — shorthand for `restore --last` (toggles the previous restore).
- `rewind run [--rollback] [-m MSG] [--no-snapshot] -- CMD [ARGS...]` — snapshots before running a command, records command/exit code/duration in snapshot metadata, passes the child's exit code through, and restores the snapshot automatically on failure with `--rollback`.
- `rewind watch [--debounce MS] [--max-wait MS]` — foreground FSEvents watcher that snapshots after changes settle (default 2 s debounce, 30 s max wait) and prints a restore hint when a file is deleted.
- `rewind gc [--dry-run]` and `rewind forget SNAP` — retention-based cleanup (20 newest, hourly for 24 h, daily for 7 days, pins kept forever), removal of incomplete snapshots and deferred restore trash, and immediate deletion of a snapshot or pin (pinned snapshots can only be deleted by pin name; deleting them by snapshot id is rejected).
- `.rewindignore` excludes (anchored patterns, `*` within a segment, trailing `/` for directories), applied at snapshot time and honoured by full-folder restores (union of current and snapshot rules; nested excluded paths are preserved via a staging overlay). `restore --path DIR` ignores `.rewindignore` and replaces the whole directory, moving excluded descendants of the live directory to `.rewind/tmp/trash-*` until `gc`.
- Single-writer `flock` locking around snapshot/restore/gc operations.
- `scripts/release.sh` — universal release build, tarball + `.sha256`, rendered Homebrew formula (`packaging/rewindfs.rb.tmpl`).
- `scripts/install.sh` — checksum-verified one-line installer.
- `scripts/demo.sh` — self-checking 30-second demo (failed migration rollback, deleted folder recovery).
- `.github/workflows/release.yml` — publishes release artifacts on `v*` tags.
- `bench/bench.cpp` (`rewind_bench --check`) — benchmark harness with four 5× regression gates.
- MIT license, English README (`README.md`), Korean README (`README.ko.md`).

### Performance

Measured on Apple M5, 24 GiB RAM, macOS 27.2.1, APFS, Release build (`rewind_bench`, two runs at `3f902f9`):

| Scenario | Files | Snapshot | Diff | Full restore (incl. `pre-restore`) | Snapshot metadata | 1 MB overwrite |
|---|---|---|---|---|---|---|
| 10k × 4 KB | 10,000 | 66–70 ms | 61–63 ms | 185–187 ms | 2.3–2.8 MiB (0.23–0.28 KiB/file) | — |
| 100k × 1 KB | 100,000 | 748–763 ms | 631–661 ms | 1,964–2,023 ms | 28–30 MiB (0.29–0.30 KiB/file) | — |
| 200 × 1 MB | 200 | 22–25 ms | 11–13 ms | 76–86 ms | 124–152 KiB | 1,024–1,028 KiB |

- File data is shared copy-on-write; each snapshot adds roughly 0.3–0.45 KiB of metadata per file (measured 0.23–0.30 KiB/file).
- All four regression gates pass (`snap_10k` ≤ 750 ms, `restore_10k` ≤ 1,750 ms, `snap_100k` ≤ 5,000 ms, `restore_100k` ≤ 12,500 ms).

### Limitations

- macOS + APFS only; Linux (`FICLONE` + inotify) is planned for v0.2.
- Snapshots live in `.rewind/` inside the folder, so rewindfs is not a backup against disk loss or deleting the whole folder.
- Hardlinks are flattened on clone.
- Files being written can be snapshotted in a torn state; there is no quiescing.
- FIFOs/sockets inside wholly-cloned subtrees are preserved as-is; top-level or slow-path special files are skipped.
- A nested `.rewind` directory (depth ≥ 1) is treated as ordinary content.
- ACLs and BSD file flags are not guaranteed to be preserved.
- Restore moves replaced trees to `.rewind/tmp/trash-*`; space is reclaimed by `rewind gc` (deferred deletion keeps restore fast).
- Watcher: the clone-event watermark is a global event id sampled ~20 ms after each auto snapshot finishes (including any automatic GC work), so clone-type changes (`cp -c`, `cp -cR`, Finder duplicate) anywhere in the watched tree during a snapshot plus the settle window are dropped until the next non-clone change triggers a snapshot. `.rewindignore` edits and deleting/renaming the watched root require restarting `watch`.
- `watch` runs in the foreground only; there is no launchd agent.
- Quiesce processes that write to the tree before restoring.
- `undo` / `restore --last` toggle because restores save a `pre-restore` snapshot first.
- Some status messages are Korean-only.

[Unreleased]: https://github.com/jeonjw85/rewindfs/compare/v0.3.1...HEAD
[0.3.1]: https://github.com/jeonjw85/rewindfs/compare/v0.3.0...v0.3.1
[0.3.0]: https://github.com/jeonjw85/rewindfs/compare/v0.2.1...v0.3.0
[0.2.1]: https://github.com/jeonjw85/rewindfs/compare/v0.2.0...v0.2.1
[0.2.0]: https://github.com/jeonjw85/rewindfs/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/jeonjw85/rewindfs/releases/tag/v0.1.0
