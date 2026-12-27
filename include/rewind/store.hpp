#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <rewind/ignore.hpp>
#include <rewind/types.hpp>

namespace rewindfs::platform {
class FileLock;
}

namespace rewindfs::store {

struct Root {
    std::filesystem::path path;  // canonical

    std::filesystem::path dot_rewind() const { return path / ".rewind"; }
    std::filesystem::path snapshots_dir() const { return dot_rewind() / "snapshots"; }
    std::filesystem::path tmp_dir() const { return dot_rewind() / "tmp"; }
    std::filesystem::path lock_path() const { return dot_rewind() / "lock"; }
    std::filesystem::path config_path() const { return dot_rewind() / "config.json"; }
    std::filesystem::path snapshot_dir(const std::string& id) const { return snapshots_dir() / id; }
    std::filesystem::path snapshot_tree_dir(const std::string& id) const { return snapshot_dir(id) / "tree"; }
};

// Advisory inter-process lock (flock on POSIX, LockFileEx on Windows) with
// 50ms retry up to timeout_ms.
class Lock {
public:
    Lock(const Root& root, bool exclusive, int timeout_ms = 2000);
    ~Lock();
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

private:
    std::unique_ptr<platform::FileLock> lock_;
};

std::optional<Root> find_root(const std::filesystem::path& start);
Root resolve_root(const std::optional<std::filesystem::path>& root_flag);
Config load_config(const Root& root);     // lock-free
IgnoreRules load_ignore(const Root& root);  // lock-free

struct InitOptions {
    bool force = false;
    bool no_gitignore = false;
};

struct InitResult {
    std::string snapshot_id;
    int file_count = 0;
    std::vector<std::string> excluded;
};

int count_snapshot_files(const std::filesystem::path& root, const IgnoreRules& rules);  // regular file + symlink만
void enforce_file_limit(int file_count, int max_files, bool force);
InitResult init_root(const std::filesystem::path& dir, const InitOptions& opts);

struct CreateOptions {
    SnapshotKind kind = SnapshotKind::Manual;
    std::string message;
    std::optional<std::string> pin;
    bool pin_force = false;
    std::optional<int> file_count;
    std::optional<CommandInfo> command;
};

struct CreatedSnapshot {
    std::string id;
    std::string message;
};

CreatedSnapshot create_snapshot(const Root& root, const CreateOptions& opts);
// 호출자가 이미 Lock(root, true)을 보유할 때 전용. 락을 잡지 않는다.
CreatedSnapshot create_snapshot_locked(const Root& root, const CreateOptions& opts);

std::vector<Meta> list_snapshots(const Root& root);          // 최신순, meta 없는/깨진 dir 무시
std::vector<Meta> list_snapshots_locked(const Root& root);   // 호출자가 이미 Lock을 보유할 때 전용
std::optional<Meta> find_snapshot(const Root& root, const std::string& id_or_pin);
std::optional<Meta> find_snapshot_unlocked(const Root& root, const std::string& id_or_pin);  // 호출자가 이미 Lock을 보유할 때 전용
std::string resolve_snapshot_arg(const Root& root, const std::string& id_or_pin);  // id 일치 우선, 그다음 pin
std::string latest_id(const Root& root);
std::string latest_id_locked(const Root& root);  // 호출자가 이미 Lock을 보유할 때 전용
std::optional<Meta> read_meta(const std::filesystem::path& snapshot_dir);  // lock-free
void update_meta(const Root& root, const Meta& meta);
void update_meta_locked(const Root& root, const Meta& meta);  // 호출자가 이미 Lock(root, true)을 보유할 때 전용

std::vector<std::string> select_for_deletion(const std::vector<Meta>& newest_first, const RetentionConfig& cfg,
                                             int64_t now_unix);

struct GcOptions {
    bool dry_run = false;
};

struct GcResult {
    size_t kept = 0;
    std::vector<std::string> deleted;
    size_t removed_incomplete = 0;
    size_t removed_tmp = 0;
};

GcResult run_gc(const Root& root, const GcOptions& opts);

struct ForgetResult {
    std::string deleted_id;
    bool was_pin = false;
};

ForgetResult forget_snapshot(const Root& root, const std::string& arg);

struct RestoreOptions {
    std::string snapshot_id;
    std::optional<std::string> path;
    std::string pre_restore_message;  // 비면 "before restore to <snapshot_id>"
};

struct RestoreResult {
    std::string snapshot_id;
    std::optional<std::string> pre_restore_id;
    size_t entries_affected = 0;
};

RestoreResult restore_snapshot(const Root& root, const RestoreOptions& opts);

}  // namespace rewindfs::store
