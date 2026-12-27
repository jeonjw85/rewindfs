#include <rewind/cli.hpp>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include <rewind/diff.hpp>
#include <rewind/fsops.hpp>
#include <rewind/run.hpp>
#include <rewind/store.hpp>
#include <rewind/types.hpp>
#include <rewind/version.hpp>
#include <rewind/watch.hpp>

namespace rewindfs::cli {
namespace {

namespace fs = std::filesystem;

// Thrown when --help/-h is seen before a `--` token; run() turns it into usage
// output and exit code 0.
struct HelpRequested {};

void print_usage(std::ostream& os) {
    os << "usage: rewind [--root DIR] <command> [options]\n"
       << "\n"
       << "copy-on-write snapshot checkpoints for your folder.\n"
       << "\n"
       << "commands:\n"
       << "  init [DIR] [--force] [--no-gitignore]  initialize a repository and take the first snapshot\n"
       << "  snap [-m MSG] [--pin NAME] [--force]   create a snapshot\n"
       << "  log [-n N] [--stat] [--json]           list snapshots, newest first\n"
       << "  diff A [B] [--json]                    show changes from A to B (B defaults to current)\n"
       << "  gc [--dry-run]                         remove snapshots beyond the retention policy\n"
       << "  forget SNAP                            delete a snapshot or pin\n"
       << "  restore (SNAP | --last) [--path REL] [--dry-run]  restore files from a snapshot\n"
       << "  undo                                   restore the latest snapshot (same as restore --last)\n"
       << "  run [--rollback] [-m MSG] [--no-snapshot] -- CMD [ARGS...]  snapshot, then run a command\n"
       << "  watch [--debounce MS] [--max-wait MS]  watch for changes and snapshot automatically\n"
       << "  help [command]                         show this help\n"
       << "\n"
       << "global options:\n"
       << "  --root DIR  use the repository at DIR (may appear anywhere before --)\n"
       << "  --version   print version\n"
       << "  --help      show this help\n";
}

bool is_known_command(const std::string& name) {
    return name == "init" || name == "snap" || name == "log" || name == "diff" || name == "gc" ||
           name == "forget" || name == "restore" || name == "undo" || name == "run" || name == "watch" ||
           name == "help";
}

bool is_option_token(const std::string& token) {
    return token.size() > 1 && token[0] == '-';
}

// Consumes the token after an option verbatim (even if it starts with '-') and
// advances i past both tokens.
std::string take_value(const std::vector<std::string>& args, size_t& i, const std::string& option) {
    if (i + 1 >= args.size()) {
        throw UsageError(option + " 옵션에 값이 필요합니다");
    }
    std::string value = args[i + 1];
    i += 2;
    return value;
}

int parse_non_negative_int(const std::string& text, const std::string& option) {
    long long value = 0;
    const char* first = text.data();
    const char* last = first + text.size();
    const auto [ptr, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || ptr != last || value < 0 || value > std::numeric_limits<int>::max()) {
        throw UsageError(option + " 값이 올바르지 않습니다: " + text);
    }
    return static_cast<int>(value);
}

int parse_count(const std::string& text) {
    return parse_non_negative_int(text, "-n");
}

std::optional<std::string> read_gitignore_contents(const fs::path& dir) {
    std::error_code ec;
    const fs::path base = fs::weakly_canonical(dir, ec);
    if (ec) {
        return std::nullopt;
    }
    std::error_code type_ec;
    if (!fs::is_regular_file(base / ".gitignore", type_ec) || type_ec) {
        return std::nullopt;
    }
    try {
        return fsops::read_file(base / ".gitignore");
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

int cmd_init(const std::vector<std::string>& args, const std::optional<fs::path>& root_flag) {
    if (root_flag.has_value()) {
        throw UsageError("init 명령에는 --root를 사용할 수 없습니다 — 폴더를 인자로 지정하세요");
    }
    store::InitOptions opts;
    std::optional<fs::path> dir;
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                throw UsageError("init 명령에는 --root를 사용할 수 없습니다 — 폴더를 인자로 지정하세요");
            }
            if (token == "--force") {
                opts.force = true;
                ++i;
                continue;
            }
            if (token == "--no-gitignore") {
                opts.no_gitignore = true;
                ++i;
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        if (dir.has_value()) {
            throw UsageError("예상치 않은 인자입니다: " + token);
        }
        dir = fs::path(token);
        ++i;
    }

    const fs::path target = dir.has_value() ? *dir : fs::current_path();
    const std::optional<std::string> gitignore_before = read_gitignore_contents(target);
    const store::InitResult result = store::init_root(target, opts);
    const std::optional<store::Root> root = store::find_root(target);
    if (!root.has_value()) {
        throw Error("초기화 후 저장소 루트를 찾을 수 없습니다: " + target.string());
    }
    const std::optional<std::string> gitignore_after = read_gitignore_contents(target);
    const bool gitignore_updated = gitignore_after.has_value() && gitignore_after != gitignore_before;

    std::string out;
    out += "initialized " + root->path.string() + "\n";
    out += "snapshot: " + result.snapshot_id + "\n";
    out += "files: " + std::to_string(result.file_count) + "\n";
    out += "excluded: ";
    for (size_t k = 0; k < result.excluded.size(); ++k) {
        if (k > 0) {
            out += ", ";
        }
        out += result.excluded[k];
    }
    out += "\n";
    if (gitignore_updated) {
        out += ".gitignore에 .rewind/ 추가\n";
    }
    std::cout << out;
    return 0;
}

int cmd_snap(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    std::string message;
    std::optional<std::string> pin;
    bool force = false;
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            if (token == "-m") {
                message = take_value(args, i, token);
                continue;
            }
            if (token == "--pin") {
                pin = take_value(args, i, token);
                continue;
            }
            if (token == "--force") {
                force = true;
                ++i;
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        throw UsageError("예상치 않은 인자입니다: " + token);
    }

    const store::Root root = store::resolve_root(root_flag);
    store::CreateOptions opts;
    opts.kind = pin.has_value() ? SnapshotKind::Pin : SnapshotKind::Manual;
    opts.message = message;
    opts.pin = pin;
    opts.pin_force = force;
    const store::CreatedSnapshot created = store::create_snapshot(root, opts);
    std::cout << created.id << '\n';
    return 0;
}

int cmd_log(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    int count = 20;
    bool stat = false;
    bool json = false;
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            if (token == "-n") {
                count = parse_count(take_value(args, i, token));
                continue;
            }
            if (token == "--stat") {
                stat = true;
                ++i;
                continue;
            }
            if (token == "--json") {
                json = true;
                ++i;
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        throw UsageError("예상치 않은 인자입니다: " + token);
    }

    const store::Root root = store::resolve_root(root_flag);
    const std::vector<Meta> snaps = store::list_snapshots(root);
    const size_t limit = std::min(snaps.size(), static_cast<size_t>(count));

    std::string out;
    if (json) {
        out += '[';
        for (size_t k = 0; k < limit; ++k) {
            if (k > 0) {
                out += ',';
            }
            out += meta_to_json(snaps[k]);
        }
        out += "]\n";
    } else {
        for (size_t k = 0; k < limit; ++k) {
            const Meta& meta = snaps[k];
            out += meta.id;
            out += '\t';
            out += to_string(meta.kind);
            out += '\t';
            out += meta.pin.has_value() ? *meta.pin : std::string("-");
            out += '\t';
            out += meta.message;
            if (stat) {
                size_t changed = 0;
                // Compare with the next older snapshot in the full list, even
                // when -n trimmed the rows we print.
                if (k + 1 < snaps.size()) {
                    changed = diff::diff_snapshots(root, snaps[k].id, snaps[k + 1].id).size();
                }
                out += '\t';
                out += std::to_string(changed);
                out += " changed";
            }
            out += '\n';
        }
    }
    std::cout << out;
    return 0;
}

int cmd_diff(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    bool json = false;
    bool options_ended = false;
    std::vector<std::string> positionals;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            if (token == "--json") {
                json = true;
                ++i;
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        positionals.push_back(token);
        ++i;
    }
    if (positionals.empty()) {
        throw UsageError("diff 명령에는 스냅샷 인자가 필요합니다: diff A [B]");
    }
    if (positionals.size() > 2) {
        throw UsageError("예상치 않은 인자입니다: " + positionals[2]);
    }
    const std::string& a = positionals[0];
    const std::string b = positionals.size() == 2 ? positionals[1] : "current";

    const store::Root root = store::resolve_root(root_flag);
    const std::vector<diff::Entry> entries = diff::diff_snapshots(root, a, b);
    if (json) {
        std::cout << diff::format_json(entries) << '\n';
    } else {
        std::cout << diff::format_human(entries);
    }
    return 0;
}

int cmd_gc(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    bool dry_run = false;
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            if (token == "--dry-run") {
                dry_run = true;
                ++i;
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        throw UsageError("예상치 않은 인자입니다: " + token);
    }

    const store::Root root = store::resolve_root(root_flag);
    const store::GcResult result = store::run_gc(root, store::GcOptions{dry_run});
    std::cout << "deleted " << result.deleted.size() << " snapshots, " << result.removed_incomplete
              << " incomplete, " << result.removed_tmp << " tmp; kept " << result.kept << '\n';
    return 0;
}

int cmd_forget(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    std::optional<std::string> target;
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        if (target.has_value()) {
            throw UsageError("예상치 않은 인자입니다: " + token);
        }
        target = token;
        ++i;
    }
    if (!target.has_value()) {
        throw UsageError("forget 명령에는 스냅샷 인자가 필요합니다");
    }

    const store::Root root = store::resolve_root(root_flag);
    const store::ForgetResult result = store::forget_snapshot(root, *target);
    std::cout << "deleted " << result.deleted_id << '\n';
    return 0;
}

int run_restore(const store::Root& root, const std::string& snapshot_id, const std::optional<std::string>& raw_path,
                bool dry_run) {
    if (dry_run) {
        std::vector<diff::Entry> entries = diff::diff_snapshots(root, snapshot_id, "current");
        if (raw_path.has_value()) {
            const std::string rel = fsops::normalize_rel_path(*raw_path);
            std::vector<diff::Entry> filtered;
            for (diff::Entry& entry : entries) {
                if (entry.path == rel || entry.path.starts_with(rel + "/")) {
                    filtered.push_back(std::move(entry));
                }
            }
            entries = std::move(filtered);
        }
        const diff::Summary summary = diff::summarize(entries);
        std::string out = std::to_string(summary.added) + " added, " + std::to_string(summary.modified) +
                          " modified, " + std::to_string(summary.removed) + " removed\n";
        const size_t limit = std::min<size_t>(entries.size(), 20);
        const std::vector<diff::Entry> shown(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(limit));
        out += diff::format_human(shown);
        std::cout << out;
        return 0;
    }
    store::RestoreOptions opts;
    opts.snapshot_id = snapshot_id;
    opts.path = raw_path;
    const store::RestoreResult result = store::restore_snapshot(root, opts);
    const std::string backup = result.pre_restore_id.has_value() ? *result.pre_restore_id : std::string("-");
    std::cout << "restored " << result.entries_affected << " entries from " << result.snapshot_id
              << " (backup: " << backup << ")\n";
    return 0;
}

int cmd_restore(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    bool last = false;
    bool dry_run = false;
    std::optional<std::string> path;
    std::optional<std::string> snap;
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            if (token == "--last") {
                last = true;
                ++i;
                continue;
            }
            if (token == "--path") {
                path = take_value(args, i, token);
                continue;
            }
            if (token == "--dry-run") {
                dry_run = true;
                ++i;
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        if (snap.has_value()) {
            throw UsageError("예상치 않은 인자입니다: " + token);
        }
        snap = token;
        ++i;
    }
    if (last && snap.has_value()) {
        throw UsageError("스냅샷 인자와 --last는 함께 사용할 수 없습니다");
    }
    if (!last && !snap.has_value()) {
        throw UsageError("restore 명령에는 스냅샷 인자 또는 --last가 필요합니다");
    }

    const store::Root root = store::resolve_root(root_flag);
    const std::string id = last ? store::latest_id(root) : store::resolve_snapshot_arg(root, *snap);
    return run_restore(root, id, path, dry_run);
}

int cmd_undo(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        throw UsageError("예상치 않은 인자입니다: " + token);
    }
    const store::Root root = store::resolve_root(root_flag);
    return run_restore(root, store::latest_id(root), std::nullopt, false);
}

int cmd_run(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    run::RunOptions opts;
    bool options_ended = false;
    size_t i = 0;
    for (; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            break;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            if (token == "--rollback") {
                opts.rollback = true;
                ++i;
                continue;
            }
            if (token == "-m") {
                opts.message = take_value(args, i, token);
                continue;
            }
            if (token == "--no-snapshot") {
                opts.no_snapshot = true;
                ++i;
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        throw UsageError("run 명령에는 '--' 뒤에 실행할 명령이 필요합니다: run [options] -- CMD [ARGS...]");
    }
    if (!options_ended) {
        throw UsageError("run 명령에는 '--'가 필요합니다: run [options] -- CMD [ARGS...]");
    }
    opts.argv.assign(args.begin() + static_cast<std::ptrdiff_t>(i), args.end());
    if (opts.argv.empty()) {
        throw UsageError("run 명령에는 실행할 명령이 필요합니다: run [options] -- CMD [ARGS...]");
    }

    const store::Root root = store::resolve_root(root_flag);
    const run::RunResult result = run::run_command(root, opts);
    return result.exit_code;
}

int cmd_watch(const std::vector<std::string>& args, std::optional<fs::path>& root_flag) {
    watch::WatchOptions opts;
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                root_flag = fs::path(take_value(args, i, token));
                continue;
            }
            if (token == "--debounce") {
                opts.debounce_ms = parse_non_negative_int(take_value(args, i, token), token);
                continue;
            }
            if (token == "--max-wait") {
                opts.max_wait_ms = parse_non_negative_int(take_value(args, i, token), token);
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        throw UsageError("예상치 않은 인자입니다: " + token);
    }

    const store::Root root = store::resolve_root(root_flag);
    return watch::run_watch(root, opts);
}

int cmd_help(const std::vector<std::string>& args) {
    std::optional<std::string> topic;
    bool options_ended = false;
    for (size_t i = 0; i < args.size();) {
        const std::string token = args[i];
        if (!options_ended && token == "--") {
            options_ended = true;
            ++i;
            continue;
        }
        if (!options_ended && is_option_token(token)) {
            if (token == "--help" || token == "-h") {
                throw HelpRequested{};
            }
            if (token == "--root") {
                if (i + 1 >= args.size()) {
                    throw UsageError("--root 옵션에 값이 필요합니다");
                }
                i += 2;
                continue;
            }
            throw UsageError("알 수 없는 옵션: " + token);
        }
        if (topic.has_value()) {
            throw UsageError("예상치 않은 인자입니다: " + token);
        }
        topic = token;
        ++i;
    }
    if (topic.has_value() && !is_known_command(*topic)) {
        throw UsageError("알 수 없는 명령: " + *topic);
    }
    print_usage(std::cout);
    return 0;
}

int run_impl(int argc, char** argv) {
    std::vector<std::string> args;
    if (argc > 1) {
        args.reserve(static_cast<size_t>(argc - 1));
    }
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }

    std::optional<fs::path> root_flag;
    size_t i = 0;
    while (i < args.size()) {
        const std::string token = args[i];
        if (token == "--root") {
            root_flag = fs::path(take_value(args, i, token));
        } else if (token == "--help" || token == "-h") {
            print_usage(std::cout);
            return 0;
        } else if (token == "--version") {
            std::cout << "rewind " << kVersion << '\n';
            return 0;
        } else if (token == "--") {
            throw UsageError("명령이 필요합니다 (rewind --help로 사용법을 확인하세요)");
        } else if (is_option_token(token)) {
            throw UsageError("알 수 없는 옵션: " + token);
        } else {
            break;
        }
    }
    if (i >= args.size()) {
        throw UsageError("명령이 필요합니다 (rewind --help로 사용법을 확인하세요)");
    }

    const std::string command = args[i++];
    const std::vector<std::string> rest(args.begin() + static_cast<std::ptrdiff_t>(i), args.end());
    if (command == "init") {
        return cmd_init(rest, root_flag);
    }
    if (command == "snap") {
        return cmd_snap(rest, root_flag);
    }
    if (command == "log") {
        return cmd_log(rest, root_flag);
    }
    if (command == "diff") {
        return cmd_diff(rest, root_flag);
    }
    if (command == "gc") {
        return cmd_gc(rest, root_flag);
    }
    if (command == "forget") {
        return cmd_forget(rest, root_flag);
    }
    if (command == "restore") {
        return cmd_restore(rest, root_flag);
    }
    if (command == "undo") {
        return cmd_undo(rest, root_flag);
    }
    if (command == "run") {
        return cmd_run(rest, root_flag);
    }
    if (command == "watch") {
        return cmd_watch(rest, root_flag);
    }
    if (command == "help") {
        return cmd_help(rest);
    }
    throw UsageError("알 수 없는 명령: " + command);
}

}  // namespace

int run(int argc, char** argv) {
    try {
        return run_impl(argc, argv);
    } catch (const HelpRequested&) {
        print_usage(std::cout);
        return 0;
    }
}

}  // namespace rewindfs::cli
