#include <rewind/store.hpp>

#include <rewind/fsops.hpp>
#include <rewind/ignore.hpp>
#include <rewind/platform.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rewindfs::store {

namespace {

namespace fs = std::filesystem;

constexpr const char* kNotInitialized = ".rewind를 찾을 수 없습니다 — 먼저 'rewind init'을 실행하세요";

Root make_root_canonical(const fs::path& p) {
    Root r;
    r.path = p;
    return r;
}

bool has_gitignore_line(const std::string& content, const std::string& line) {
    size_t start = 0;
    while (start <= content.size()) {
        size_t nl = content.find('\n', start);
        if (nl == std::string::npos) {
            nl = content.size();
        }
        std::string current = content.substr(start, nl - start);
        if (!current.empty() && current.back() == '\r') {
            current.pop_back();
        }
        if (current == line) {
            return true;
        }
        if (nl == content.size()) {
            break;
        }
        start = nl + 1;
    }
    return false;
}

void ensure_gitignore(const fs::path& path) {
    const std::string line = ".rewind/";
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) {
        throw Error(ec.message() + " — " + path.string());
    }
    std::string content;
    if (exists) {
        if (!fs::is_regular_file(path, ec)) {
            return;  // .gitignore가 파일이 아니면 건드리지 않는다
        }
        content = fsops::read_file(path);
    }
    if (has_gitignore_line(content, line)) {
        return;
    }
    if (!content.empty() && content.back() != '\n') {
        content.push_back('\n');
    }
    content += line;
    content.push_back('\n');
    fsops::atomic_write_file(path, content);
}

}  // namespace

Lock::Lock(const Root& root, bool exclusive, int timeout_ms)
    : lock_(std::make_unique<platform::FileLock>(root.lock_path(), exclusive, timeout_ms)) {}

Lock::~Lock() = default;

std::optional<Root> find_root(const fs::path& start) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(start, ec);
    if (ec) {
        p = fs::absolute(start, ec);
        if (ec) {
            return std::nullopt;
        }
    }
    if (p.empty()) {
        return std::nullopt;
    }
    std::error_code st_ec;
    const fs::file_status st = fs::status(p, st_ec);
    if (!st_ec && fs::exists(st) && !fs::is_directory(st)) {
        p = p.parent_path();
    }
    while (!p.empty()) {
        std::error_code e;
        if (fs::is_directory(p / ".rewind", e)) {
            std::error_code cec;
            fs::path canon = fs::canonical(p, cec);
            if (cec) {
                return std::nullopt;
            }
            return make_root_canonical(canon);
        }
        const fs::path parent = p.parent_path();
        if (parent == p) {
            break;
        }
        p = parent;
    }
    return std::nullopt;
}

Root resolve_root(const std::optional<fs::path>& root_flag) {
    std::optional<Root> found;
    if (root_flag.has_value()) {
        std::error_code ec;
        fs::path base = fs::weakly_canonical(*root_flag, ec);
        if (ec) {
            base = fs::absolute(*root_flag, ec);
        }
        if (!ec && !base.empty()) {
            std::error_code e;
            if (fs::is_directory(base / ".rewind", e)) {
                std::error_code cec;
                fs::path canon = fs::canonical(base, cec);
                if (!cec) {
                    found = make_root_canonical(canon);
                }
            }
        }
    } else {
        std::error_code ec;
        const fs::path cwd = fs::current_path(ec);
        if (!ec) {
            found = find_root(cwd);
        }
    }
    if (!found.has_value()) {
        throw Error(kNotInitialized);
    }
    return *found;
}

Config load_config(const Root& root) {
    return config_from_json(fsops::read_file(root.config_path()));
}

IgnoreRules load_ignore(const Root& root) {
    return load_ignore_file(root.path / ".rewindignore");
}

int count_snapshot_files(const fs::path& root, const IgnoreRules& rules) {
    int count = 0;
    auto walk = [&](auto&& self, const fs::path& dir, const std::string& rel_prefix) -> void {
        std::error_code ec;
        fs::directory_iterator it(dir, ec);
        if (ec) {
            throw Error(ec.message() + " — " + dir.string());
        }
        const fs::directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec) {
                throw Error(ec.message() + " — " + dir.string());
            }
            const fs::directory_entry& entry = *it;
            const std::string name = entry.path().filename().string();
            const std::string child_rel = rel_prefix.empty() ? name : rel_prefix + "/" + name;

            std::error_code sec;
            const fs::file_status status = entry.symlink_status(sec);
            if (sec) {
                throw Error(sec.message() + " — " + entry.path().string());
            }
            const bool is_dir = fs::is_directory(status);
            if (rules.is_excluded(child_rel, is_dir)) {
                continue;
            }
            if (is_dir) {
                self(self, entry.path(), child_rel);
            } else if (fs::is_regular_file(status) || fs::is_symlink(status)) {
                ++count;
            }
        }
    };
    walk(walk, root, "");
    return count;
}

void enforce_file_limit(int file_count, int max_files, bool force) {
    if (force) {
        return;
    }
    if (file_count > max_files) {
        throw Error("파일 수 " + std::to_string(file_count) + "개가 max_files(" + std::to_string(max_files) +
                    ")를 초과했습니다 — .rewindignore에 제외 경로를 추가하거나 --force로 강행하세요");
    }
}

InitResult init_root(const fs::path& dir, const InitOptions& opts) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
        fs::create_directories(dir, ec);
        if (ec) {
            throw Error(ec.message() + " — " + dir.string());
        }
    }
    fs::path root_path = fs::canonical(dir, ec);
    if (ec) {
        throw Error(ec.message() + " — " + dir.string());
    }
    const Root root = make_root_canonical(root_path);

    if (fs::exists(root.dot_rewind(), ec)) {
        throw Error("이미 초기화된 폴더입니다");
    }
    if (!fsops::clone_supported(root_path)) {
        throw Error(platform::clone_requirement_message());
    }

    bool created_dot_rewind = false;
    bool created_ignore = false;
    const fs::path ignore_path = root.path / ".rewindignore";
    try {
        platform::create_directory(root.dot_rewind(), 0700);
        created_dot_rewind = true;
        platform::set_mode(root.dot_rewind(), 0700);
        for (const fs::path& d : {root.snapshots_dir(), root.tmp_dir()}) {
            platform::create_directory(d, 0700);
        }
        fsops::atomic_write_file(root.lock_path(), "", 0600);

        fsops::atomic_write_file(root.config_path(), config_to_json(Config{}));

        const bool ignore_existed = fs::exists(ignore_path, ec);
        if (ec) {
            throw Error(ec.message() + " — " + ignore_path.string());
        }
        if (!ignore_existed) {
            fsops::atomic_write_file(ignore_path, default_rewindignore_text());
            created_ignore = true;
        }

        const Config config = load_config(root);
        const IgnoreRules rules = load_ignore(root);
        const int count = count_snapshot_files(root.path, rules);
        enforce_file_limit(count, config.max_files, opts.force);

        const CreatedSnapshot created =
            create_snapshot(root, CreateOptions{.kind = SnapshotKind::Init, .file_count = count});

        if (!opts.no_gitignore && fs::is_directory(root.path / ".git")) {
            ensure_gitignore(root.path / ".gitignore");
        }

        InitResult result;
        result.snapshot_id = created.id;
        result.file_count = count;
        result.excluded = rules.patterns();
        return result;
    } catch (...) {
        if (created_dot_rewind) {
            fsops::remove_tree_quiet(root.dot_rewind());
        }
        if (created_ignore) {
            std::error_code rec;
            fs::remove(ignore_path, rec);
        }
        throw;
    }
}

std::optional<Meta> read_meta(const fs::path& snapshot_dir) {
    if (snapshot_dir.filename().empty()) {
        return std::nullopt;
    }
    try {
        const std::string text = fsops::read_file(snapshot_dir / "meta.json");
        Meta meta = meta_from_json(text);
        if (meta.id != snapshot_dir.filename().string()) {
            return std::nullopt;
        }
        return meta;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::vector<Meta> list_snapshots_locked(const Root& root) {
    std::vector<Meta> out;
    std::error_code ec;
    fs::directory_iterator it(root.snapshots_dir(), ec);
    if (ec) {
        return out;
    }
    const fs::directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        const fs::directory_entry& entry = *it;
        std::error_code sec;
        if (!entry.is_directory(sec) || sec) {
            continue;
        }
        if (auto meta = read_meta(entry.path())) {
            out.push_back(std::move(*meta));
        }
    }
    std::sort(out.begin(), out.end(), [](const Meta& a, const Meta& b) { return a.id > b.id; });
    return out;
}

std::vector<Meta> list_snapshots(const Root& root) {
    const Lock lock(root, false);
    return list_snapshots_locked(root);
}

std::optional<Meta> find_snapshot_unlocked(const Root& root, const std::string& id_or_pin) {
    if (parse_snapshot_id(id_or_pin).has_value()) {
        if (auto meta = read_meta(root.snapshot_dir(id_or_pin))) {
            return meta;
        }
    }
    for (const Meta& meta : list_snapshots_locked(root)) {
        if (meta.pin.has_value() && *meta.pin == id_or_pin) {
            return meta;
        }
    }
    return std::nullopt;
}

std::optional<Meta> find_snapshot(const Root& root, const std::string& id_or_pin) {
    const Lock lock(root, false);
    return find_snapshot_unlocked(root, id_or_pin);
}

std::string resolve_snapshot_arg(const Root& root, const std::string& id_or_pin) {
    const Lock lock(root, false);
    if (auto meta = find_snapshot_unlocked(root, id_or_pin)) {
        return meta->id;
    }
    throw Error("스냅샷을 찾을 수 없습니다: " + id_or_pin);
}

std::string latest_id_locked(const Root& root) {
    const std::vector<Meta> snaps = list_snapshots_locked(root);
    if (snaps.empty()) {
        throw Error("스냅샷이 없습니다");
    }
    return snaps.front().id;
}

std::string latest_id(const Root& root) {
    const Lock lock(root, false);
    return latest_id_locked(root);
}

void update_meta_locked(const Root& root, const Meta& meta) {
    if (!parse_snapshot_id(meta.id).has_value()) {
        throw Error("잘못된 스냅샷 id: " + meta.id);
    }
    fsops::atomic_write_file(root.snapshot_dir(meta.id) / "meta.json", meta_to_json(meta));
}

void update_meta(const Root& root, const Meta& meta) {
    const Lock lock(root, true);
    update_meta_locked(root, meta);
}

std::vector<std::string> select_for_deletion(const std::vector<Meta>& newest_first, const RetentionConfig& cfg,
                                             int64_t now_unix) {
    constexpr int64_t kHour = 3600;
    constexpr int64_t kDay = 86400;
    const int64_t hourly_cutoff = now_unix - static_cast<int64_t>(cfg.keep_hourly_hours) * kHour;
    const int64_t daily_cutoff = now_unix - static_cast<int64_t>(cfg.keep_daily_days) * kDay;
    const bool use_hourly = cfg.keep_hourly_hours > 0;
    const bool use_daily = cfg.keep_daily_days > 0;
    const size_t keep_recent =
        cfg.keep_recent > 0 ? static_cast<size_t>(cfg.keep_recent) : 0;

    std::unordered_set<int64_t> seen_hours;
    std::unordered_set<int64_t> seen_days;
    std::vector<std::string> deleted;

    for (size_t i = 0; i < newest_first.size(); ++i) {
        const Meta& meta = newest_first[i];
        const std::optional<SnapshotId> parsed = parse_snapshot_id(meta.id);
        if (!parsed.has_value()) {
            continue;  // 해석할 수 없는 id는 보수적으로 보존한다
        }
        const int64_t ts = parsed->unix_seconds;
        const int64_t hour_bucket = ts / kHour;
        const int64_t day_bucket = ts / kDay;
        const bool in_hourly = use_hourly && ts >= hourly_cutoff;
        const bool in_daily = use_daily && ts >= daily_cutoff;

        const bool hour_seen = seen_hours.count(hour_bucket) != 0;
        const bool day_seen = seen_days.count(day_bucket) != 0;
        if (in_hourly) {
            seen_hours.insert(hour_bucket);
        }
        if (in_daily) {
            seen_days.insert(day_bucket);
        }

        if (meta.pin.has_value() || i < keep_recent) {
            continue;
        }
        if (in_hourly) {
            if (!hour_seen) {
                continue;
            }
        } else if (in_daily) {
            if (!day_seen) {
                continue;
            }
        }
        deleted.push_back(meta.id);
    }
    return deleted;
}

GcResult run_gc(const Root& root, const GcOptions& opts) {
    const Lock lock(root, true);
    GcResult result;
    const Config config = load_config(root);
    const std::vector<Meta> snaps = list_snapshots_locked(root);
    const int64_t now_unix = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    result.deleted = select_for_deletion(snaps, config.retention, now_unix);
    result.kept = snaps.size() - result.deleted.size();

    if (!opts.dry_run) {
        for (const std::string& id : result.deleted) {
            fsops::remove_tree(root.snapshot_dir(id));
        }
    }

    std::error_code ec;
    std::vector<fs::path> incomplete;
    fs::directory_iterator snap_it(root.snapshots_dir(), ec);
    if (!ec) {
        const fs::directory_iterator end;
        for (; snap_it != end; snap_it.increment(ec)) {
            if (ec) {
                break;
            }
            const fs::directory_entry& entry = *snap_it;
            std::error_code sec;
            const fs::file_status st = entry.symlink_status(sec);
            if (sec || !fs::is_directory(st)) {
                continue;
            }
            if (!read_meta(entry.path()).has_value()) {
                incomplete.push_back(entry.path());
            }
        }
    }
    for (const fs::path& path : incomplete) {
        if (!opts.dry_run) {
            fsops::remove_tree(path);
        }
        ++result.removed_incomplete;
    }

    std::vector<fs::path> tmp_entries;
    ec.clear();
    fs::directory_iterator tmp_it(root.tmp_dir(), ec);
    if (!ec) {
        const fs::directory_iterator end;
        for (; tmp_it != end; tmp_it.increment(ec)) {
            if (ec) {
                break;
            }
            tmp_entries.push_back(tmp_it->path());
        }
    }
    for (const fs::path& path : tmp_entries) {
        if (!opts.dry_run) {
            fsops::remove_tree(path);
        }
        ++result.removed_tmp;
    }

    return result;
}

ForgetResult forget_snapshot(const Root& root, const std::string& arg) {
    const Lock lock(root, true);
    std::optional<Meta> target;
    bool was_pin = false;
    for (const Meta& meta : list_snapshots_locked(root)) {
        if (meta.pin.has_value() && *meta.pin == arg) {
            target = meta;
            was_pin = true;
            break;
        }
    }
    if (!target.has_value() && parse_snapshot_id(arg).has_value()) {
        if (auto meta = read_meta(root.snapshot_dir(arg))) {
            if (meta->pin.has_value()) {
                throw Error("핀 스냅샷은 핀 이름으로만 삭제할 수 있습니다: " + *meta->pin);
            }
            target = meta;
        }
    }
    if (!target.has_value()) {
        throw Error("스냅샷을 찾을 수 없습니다: " + arg);
    }
    fsops::remove_tree(root.snapshot_dir(target->id));
    return ForgetResult{target->id, was_pin};
}

CreatedSnapshot create_snapshot_locked(const Root& root, const CreateOptions& opts) {
    const Config config = load_config(root);
    (void)config;  // auto_gc 조건 확인은 공개 create_snapshot 래퍼에서 한다
    const IgnoreRules rules = load_ignore(root);

    const auto now_tp = std::chrono::system_clock::now();
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_tp.time_since_epoch());
    int64_t now_unix = static_cast<int64_t>(now_ms.count() / 1000);
    int millis = static_cast<int>(now_ms.count() % 1000);
    if (millis < 0) {
        millis += 1000;
        now_unix -= 1;
    }

    const std::vector<Meta> existing = list_snapshots_locked(root);
    std::optional<std::string> latest;
    if (!existing.empty()) {
        latest = existing.front().id;
    }
    std::mt19937_64 rng(std::random_device{}());
    const std::string id = generate_snapshot_id(now_unix, latest, rng);

    const SnapshotKind kind = opts.pin.has_value() ? SnapshotKind::Pin : opts.kind;
    std::optional<Meta> previous_pin_owner;
    if (opts.pin.has_value()) {
        if (!is_valid_pin_name(*opts.pin)) {
            throw Error("핀 이름은 [A-Za-z0-9][A-Za-z0-9._-]{0,63} 형식이어야 합니다");
        }
        for (const Meta& meta : existing) {
            if (meta.pin.has_value() && *meta.pin == *opts.pin) {
                if (!opts.pin_force) {
                    throw Error("핀 이름이 이미 있습니다 — --force로 옮기거나 다른 이름을 쓰세요");
                }
                previous_pin_owner = meta;
                break;
            }
        }
    }

    const fs::path tmp_entry = root.tmp_dir() / id;
    try {
        std::error_code ec;
        fs::create_directory(tmp_entry, ec);
        if (ec) {
            throw Error(ec.message() + " — " + tmp_entry.string());
        }
        platform::set_mode(tmp_entry, 0700);

        fsops::CloneStats stats;
        fsops::clone_root_contents(root.path, tmp_entry / "tree", rules, &stats);
        if (stats.skipped_special > 0) {
            std::cerr << "rewind: 특수 파일 " << stats.skipped_special << "개를 스냅샷에서 제외했습니다\n";
        }

        Meta meta;
        meta.schema = 1;
        meta.id = id;
        meta.created_at = format_iso8601_ms(now_unix, millis);
        meta.kind = kind;
        meta.message = opts.message;
        meta.pin = opts.pin;
        meta.excluded = rules.patterns();
        meta.file_count = opts.file_count;
        meta.command = opts.command;
        fsops::atomic_write_file(tmp_entry / "meta.json", meta_to_json(meta));

        fsops::rename_path(tmp_entry, root.snapshot_dir(id));
    } catch (...) {
        fsops::remove_tree_quiet(tmp_entry);
        throw;
    }

    if (previous_pin_owner.has_value()) {
        Meta old = *previous_pin_owner;
        old.pin = std::nullopt;
        update_meta_locked(root, old);
    }
    return CreatedSnapshot{id, opts.message};
}

CreatedSnapshot create_snapshot(const Root& root, const CreateOptions& opts) {
    CreatedSnapshot created;
    {
        const Lock lock(root, true);
        created = create_snapshot_locked(root, opts);
    }
    try {
        const Config config = load_config(root);
        if (config.auto_gc &&
            list_snapshots(root).size() > static_cast<size_t>(config.retention.keep_recent)) {
            run_gc(root, {});
        }
    } catch (const std::exception& e) {
        std::cerr << "rewind: auto_gc 실패: " << e.what() << "\n";
    }
    return created;
}

namespace {

bool entry_exists(const fs::path& p) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(p, ec);
    return !ec && fs::exists(st);
}

std::string unique_tmp_tag() {
    static const uint64_t proc_tag = [] {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    }();
    static std::atomic<uint64_t> seq{0};
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    std::random_device rd;
    const uint64_t r = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    char buf[80];
    std::snprintf(buf, sizeof buf, "%016llx-%llu-%016llx", static_cast<unsigned long long>(proc_tag),
                  static_cast<unsigned long long>(n), static_cast<unsigned long long>(r));
    return std::string(buf);
}

void ensure_dir(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        throw Error(ec.message() + " — " + dir.string());
    }
}

struct PendingMode {
    fs::path path;
    fs::perms mode;
};

void set_dir_mode(const fs::path& dir, fs::perms mode) {
    std::error_code ec;
    fs::permissions(dir, mode, fs::perm_options::replace, ec);
    if (ec) {
        throw Error(ec.message() + " — " + dir.string());
    }
}

// Creates missing stage parent directories for an excluded live entry (mirroring
// the corresponding live directories' permissions). A file or symlink in a stage
// parent position is a pre-swap conflict. Stage parents are made owner-writable
// for the duration of the overlay; their final mode is recorded in pending_modes
// and restored by the caller (also when staging fails).
void prepare_stage_parents(const fs::path& root_path, const fs::path& stage_dir, const std::string& rel_parent,
                           const std::string& entry_rel, std::vector<PendingMode>& pending_modes) {
    if (rel_parent.empty()) {
        return;
    }
    fs::path stage_cur = stage_dir;
    fs::path live_cur = root_path;
    size_t start = 0;
    while (start <= rel_parent.size()) {
        size_t slash = rel_parent.find('/', start);
        if (slash == std::string::npos) {
            slash = rel_parent.size();
        }
        const std::string comp = rel_parent.substr(start, slash - start);
        stage_cur /= comp;
        live_cur /= comp;

        std::error_code ec;
        const fs::file_status stage_st = fs::symlink_status(stage_cur, ec);
        const fs::perms owner_rwx = fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec;
        if (fs::exists(stage_st)) {
            if (!fs::is_directory(stage_st)) {  // symlink_status: a symlink is not a directory
                throw Error("제외 경로를 보존할 수 없습니다 — 경로 충돌: " + entry_rel);
            }
            const fs::perms mode = static_cast<fs::perms>(static_cast<unsigned>(stage_st.permissions()) & 07777u);
            if ((mode & owner_rwx) != owner_rwx) {
                set_dir_mode(stage_cur, mode | owner_rwx);
                pending_modes.push_back(PendingMode{stage_cur, mode});
            }
        } else {
            if (ec && ec != std::errc::no_such_file_or_directory) {
                throw Error(ec.message() + " — " + stage_cur.string());
            }
            std::error_code live_ec;
            const fs::file_status live_st = fs::symlink_status(live_cur, live_ec);
            if (live_ec || !fs::is_directory(live_st)) {
                throw Error("제외 경로를 보존할 수 없습니다 — 경로 충돌: " + entry_rel);
            }
            const fs::perms live_mode =
                static_cast<fs::perms>(static_cast<unsigned>(live_st.permissions()) & 07777u);
            std::error_code mk_ec;
            fs::create_directory(stage_cur, mk_ec);
            if (mk_ec) {
                throw Error(mk_ec.message() + " — " + stage_cur.string());
            }
            set_dir_mode(stage_cur, live_mode | owner_rwx);
            pending_modes.push_back(PendingMode{stage_cur, live_mode});
        }
        if (slash == rel_parent.size()) {
            break;
        }
        start = slash + 1;
    }
}

// Overlays live entries matched by union_rules (current ignore ∪ snapshot
// excluded) into the filtered stage tree at the same relative path. Excluded
// directories are cloned whole; non-excluded real directories are descended into
// so nested excluded paths inside them survive the top-level swap.
void overlay_excluded_into_stage(const fs::path& root_path, const fs::path& stage_dir, const IgnoreRules& rules) {
    struct ModeRestorer {
        std::vector<PendingMode> pending;
        ~ModeRestorer() {
            for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
                std::error_code ec;
                fs::permissions(it->path, it->mode, fs::perm_options::replace, ec);
            }
        }
    } modes;

    auto walk = [&](auto&& self, const fs::path& live_dir, const std::string& rel_prefix) -> void {
        std::error_code ec;
        fs::directory_iterator it(live_dir, ec);
        if (ec) {
            throw Error(ec.message() + " — " + live_dir.string());
        }
        const fs::directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec) {
                throw Error(ec.message() + " — " + live_dir.string());
            }
            const fs::path entry_path = it->path();
            const std::string name = entry_path.filename().string();
            if (rel_prefix.empty() && name == ".rewind") {
                continue;  // store directory itself; never overlay or descend into it
            }
            const std::string child_rel = rel_prefix.empty() ? name : rel_prefix + "/" + name;
            std::error_code sec;
            const fs::file_status st = fs::symlink_status(entry_path, sec);
            if (sec) {
                throw Error(sec.message() + " — " + entry_path.string());
            }
            const bool is_dir = fs::is_directory(st);
            if (rules.is_excluded(child_rel, is_dir)) {
                prepare_stage_parents(root_path, stage_dir, fs::path(child_rel).parent_path().generic_string(),
                                      child_rel, modes.pending);
                const fs::path stage_entry = stage_dir / child_rel;
                if (entry_exists(stage_entry)) {
                    throw Error("제외 경로를 보존할 수 없습니다 — 경로 충돌: " + child_rel);
                }
                fsops::clone_entry(entry_path, stage_entry);
            } else if (is_dir) {
                self(self, entry_path, child_rel);
            }
        }
    };
    walk(walk, root_path, "");
}

RestoreResult restore_snapshot_locked(const Root& root, const RestoreOptions& opts) {
    const std::optional<Meta> target = find_snapshot_unlocked(root, opts.snapshot_id);
    if (!target.has_value()) {
        throw Error("스냅샷을 찾을 수 없습니다: " + opts.snapshot_id);
    }
    const std::string target_id = target->id;
    const fs::path target_tree = root.snapshot_tree_dir(target_id);

    // 1. --path validation happens before any snapshot is created.
    std::optional<std::string> rel;
    fs::path src;
    fs::path dest;
    if (opts.path.has_value()) {
        rel = fsops::normalize_rel_path(*opts.path);
        // Reject symlink ancestors on both the live side and inside the snapshot
        // tree; a symlink as the final component restores the link itself.
        if (fsops::has_symlink_component(root.path, *rel) || fsops::has_symlink_component(target_tree, *rel)) {
            throw Error("심링크를 통과하는 경로는 복원할 수 없습니다: " + *rel);
        }
        src = target_tree / *rel;
        if (!entry_exists(src)) {
            throw Error("스냅샷에 해당 경로가 없습니다: " + *rel);
        }
        dest = root.path / *rel;
        std::error_code ec;
        if (!fs::is_directory(dest.parent_path(), ec) || ec) {
            throw Error("부모 디렉터리가 없습니다 — 부모 디렉터리를 먼저 --path로 복원하세요");
        }
    }

    // 2. Pre-restore backup, then the crash hook.
    CreateOptions pre_opts;
    pre_opts.kind = SnapshotKind::PreRestore;
    pre_opts.message = opts.pre_restore_message.empty() ? ("before restore to " + target_id)
                                                         : opts.pre_restore_message;
    const std::string pre_id = create_snapshot_locked(root, pre_opts).id;
    fsops::test_crash_point("after_pre_restore");

    const std::string tag = unique_tmp_tag();
    size_t done = 0;

    if (rel.has_value()) {
        // 3. Single-path restore. The destination's parent was validated above.
        std::error_code ec;
        const fs::file_status src_status = fs::symlink_status(src, ec);
        if (ec) {
            throw Error(ec.message() + " — " + src.string());
        }
        const fs::path trash_dir = root.tmp_dir() / ("trash-" + target_id + "-" + tag);
        const fs::path trashed = trash_dir / dest.filename();
        if (fs::is_directory(src_status)) {
            const fs::path stage_dir = root.tmp_dir() / ("stage-" + target_id + "-" + tag);
            const fs::path payload = stage_dir / "payload";
            ensure_dir(stage_dir);
            fsops::clone_entry(src, payload);
            fsops::test_crash_point("after_stage");
            if (entry_exists(dest)) {
                ensure_dir(trash_dir);
                fsops::rename_path(dest, trashed);
            }
            fsops::rename_path(payload, dest);
            // Only the staging skeleton is cleaned. The replaced destination stays in
            // tmp/trash-* for `gc` to delete: removing it dominates restore latency
            // (bench: ~85% of a full restore).
            fsops::remove_tree_quiet(stage_dir);
        } else {
            const fs::path work_dir = root.tmp_dir() / ("restore-" + target_id + "-" + tag);
            const fs::path payload = work_dir / "payload";
            ensure_dir(work_dir);
            fsops::clone_entry(src, payload);
            if (entry_exists(dest)) {
                std::error_code dest_ec;
                const fs::file_status dest_status = fs::symlink_status(dest, dest_ec);
                if (dest_ec) {
                    throw Error(dest_ec.message() + " — " + dest.string());
                }
                if (fs::is_directory(dest_status)) {
                    ensure_dir(trash_dir);
                    fsops::rename_path(dest, trashed);
                }
            }
            // rename() atomically replaces an existing file or symlink.
            fsops::rename_path(payload, dest);
            // The staging dir is cleaned; any replaced destination left in
            // tmp/trash-* is deferred to `gc` (trash deletion dominates restore latency).
            fsops::remove_tree_quiet(work_dir);
        }
        done = 1;
    } else {
        // 4. Full-tree restore.
        std::vector<std::string> lines = load_ignore(root).patterns();
        lines.insert(lines.end(), target->excluded.begin(), target->excluded.end());
        const IgnoreRules union_rules = IgnoreRules::parse_lines(lines);

        const fs::path stage_dir = root.tmp_dir() / ("stage-" + target_id + "-" + tag);
        const fs::path trash_dir = root.tmp_dir() / ("trash-" + target_id + "-" + tag);

        fsops::CloneStats stats;
        fsops::clone_root_contents(target_tree, stage_dir, union_rules, &stats);
        // Preserve excluded live paths (nested ones included) through the stage.
        overlay_excluded_into_stage(root.path, stage_dir, union_rules);
        fsops::test_crash_point("after_stage");

        std::vector<std::string> staged_list;
        {
            std::error_code ec;
            fs::directory_iterator it(stage_dir, ec);
            if (ec) {
                throw Error(ec.message() + " — " + stage_dir.string());
            }
            const fs::directory_iterator end;
            for (; it != end; it.increment(ec)) {
                if (ec) {
                    throw Error(ec.message() + " — " + stage_dir.string());
                }
                staged_list.push_back(it->path().filename().string());
            }
        }
        std::vector<std::string> live_list;
        {
            std::error_code ec;
            fs::directory_iterator it(root.path, ec);
            if (ec) {
                throw Error(ec.message() + " — " + root.path.string());
            }
            const fs::directory_iterator end;
            for (; it != end; it.increment(ec)) {
                if (ec) {
                    throw Error(ec.message() + " — " + root.path.string());
                }
                const std::string name = it->path().filename().string();
                if (name == ".rewind") {
                    continue;
                }
                // Excluded live entries are overlaid into stage_dir below, so they
                // pair with their staged copy and are never live-only deletions.
                live_list.push_back(name);
            }
        }

        // Pair staged entries with live entries. Exact names are matched first,
        // then remaining names are matched case-insensitively (ASCII fold) so a
        // case-only rename (e.g. Foo.txt -> foo.txt) is one swap instead of two
        // operations that would move the restored entry back to trash on
        // case-insensitive volumes (Windows, default APFS).
        auto fold_ascii = [](const std::string& in) {
            std::string out = in;
            for (char& c : out) {
                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return out;
        };
        std::unordered_map<std::string, size_t> live_exact;
        std::unordered_map<std::string, std::vector<size_t>> live_folded;
        for (size_t i = 0; i < live_list.size(); ++i) {
            live_exact.emplace(live_list[i], i);
            live_folded[fold_ascii(live_list[i])].push_back(i);
        }
        std::vector<bool> live_used(live_list.size(), false);
        struct SwapOp {
            std::string staged_name;  // empty for a live-only entry (move to trash)
            std::string live_name;    // empty when there is no live counterpart
        };
        std::vector<SwapOp> ops;
        std::vector<std::string> pending_case;
        for (const std::string& sname : staged_list) {
            auto exact = live_exact.find(sname);
            if (exact != live_exact.end() && !live_used[exact->second]) {
                live_used[exact->second] = true;
                ops.push_back({sname, sname});
            } else {
                pending_case.push_back(sname);
            }
        }
        for (const std::string& sname : pending_case) {
            auto candidates = live_folded.find(fold_ascii(sname));
            bool matched = false;
            if (candidates != live_folded.end()) {
                for (size_t idx : candidates->second) {
                    if (!live_used[idx]) {
                        live_used[idx] = true;
                        ops.push_back({sname, live_list[idx]});
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                ops.push_back({sname, std::string()});
            }
        }
        for (size_t i = 0; i < live_list.size(); ++i) {
            if (!live_used[i]) {
                ops.push_back({std::string(), live_list[i]});
            }
        }

        for (const SwapOp& op : ops) {
            if (!op.staged_name.empty() && !op.live_name.empty()) {
                ensure_dir(trash_dir);
                fsops::rename_path(root.path / op.live_name, trash_dir / op.live_name);
                fsops::rename_path(stage_dir / op.staged_name, root.path / op.staged_name);
            } else if (!op.staged_name.empty()) {
                fsops::rename_path(stage_dir / op.staged_name, root.path / op.staged_name);
            } else if (!op.live_name.empty()) {
                ensure_dir(trash_dir);
                fsops::rename_path(root.path / op.live_name, trash_dir / op.live_name);
            }
            ++done;
            fsops::test_crash_point("mid_swap:" + std::to_string(done));
        }

        // Remove only the empty stage skeleton. The previous live tree stays in
        // tmp/trash-* and is deleted by `gc`: unlinking the old tree dominated
        // restore time (~85% in the benchmark), so restore returns immediately
        // after the swap and defers trash deletion to `gc`.
        fsops::remove_tree_quiet(stage_dir);
    }

    return RestoreResult{target_id, pre_id, done};
}

}  // namespace

RestoreResult restore_snapshot(const Root& root, const RestoreOptions& opts) {
    const Lock lock(root, true);
    return restore_snapshot_locked(root, opts);
}

}  // namespace rewindfs::store
