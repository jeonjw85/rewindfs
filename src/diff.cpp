#include <rewind/diff.hpp>

#include <rewind/fsops.hpp>

#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace rewindfs::diff {

namespace {

namespace fs = std::filesystem;

enum class Kind { Dir, Regular, Symlink };

struct Node {
    Kind kind = Kind::Regular;
    uint64_t size = 0;
    fs::file_time_type mtime{};
    std::string link_target;
};

[[noreturn]] void throw_ec(const fs::path& path, const std::error_code& ec) {
    throw Error(ec.message() + " — " + path.string());
}

void collect_side(const fs::path& root, const std::string& rel_prefix, const IgnoreRules& rules,
                  std::map<std::string, Node>& out) {
    const fs::path dir = rel_prefix.empty() ? root : root / rel_prefix;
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
        const fs::path entry_path = it->path();
        const std::string name = entry_path.filename().string();
        const std::string child_rel = rel_prefix.empty() ? name : rel_prefix + "/" + name;

        std::error_code sec;
        const fs::file_status status = it->symlink_status(sec);
        if (sec) {
            throw_ec(entry_path, sec);
        }
        const bool is_dir = fs::is_directory(status);
        if (rules.is_excluded(child_rel, is_dir)) {
            continue;
        }

        if (is_dir) {
            Node node;
            node.kind = Kind::Dir;
            out.emplace(child_rel, std::move(node));
            collect_side(root, child_rel, rules, out);
        } else if (fs::is_regular_file(status)) {
            std::error_code fec;
            const uint64_t size = it->file_size(fec);
            if (fec) {
                throw_ec(entry_path, fec);
            }
            const fs::file_time_type mtime = it->last_write_time(fec);
            if (fec) {
                throw_ec(entry_path, fec);
            }
            Node node;
            node.kind = Kind::Regular;
            node.size = size;
            node.mtime = mtime;
            out.emplace(child_rel, std::move(node));
        } else if (fs::is_symlink(status)) {
            std::error_code rec;
            const fs::path target = fs::read_symlink(entry_path, rec);
            if (rec) {
                throw Error(rec.message() + " — " + entry_path.string());
            }
            Node node;
            node.kind = Kind::Symlink;
            node.link_target = target.string();
            out.emplace(child_rel, std::move(node));
        }
        // 특수 파일(FIFO/소켓/장치)은 비교 대상에서 건너뛴다.
    }
}

Entry make_entry(char status, const std::string& path) {
    Entry e;
    e.status = status;
    e.path = path;
    return e;
}

}  // namespace

std::vector<Entry> diff_trees(const fs::path& a_root, const fs::path& b_root, const IgnoreRules& rules) {
    std::map<std::string, Node> a;
    std::map<std::string, Node> b;
    collect_side(a_root, "", rules, a);
    collect_side(b_root, "", rules, b);

    std::vector<Entry> entries;
    auto ai = a.begin();
    auto bi = b.begin();
    while (ai != a.end() || bi != b.end()) {
        if (bi == b.end() || (ai != a.end() && ai->first < bi->first)) {
            if (ai->second.kind != Kind::Dir) {
                entries.push_back(make_entry('D', ai->first));
            }
            ++ai;
            continue;
        }
        if (ai == a.end() || bi->first < ai->first) {
            if (bi->second.kind != Kind::Dir) {
                entries.push_back(make_entry('A', bi->first));
            }
            ++bi;
            continue;
        }

        const Node& na = ai->second;
        const Node& nb = bi->second;
        const std::string& rel = ai->first;
        if (na.kind != nb.kind) {
            Entry e = make_entry('M', rel);
            e.kind_change = true;
            entries.push_back(std::move(e));
        } else if (na.kind == Kind::Dir) {
            // 디렉터리 자체는 변경이 없으면 엔트로 내지 않는다.
        } else if (na.kind == Kind::Symlink) {
            if (na.link_target != nb.link_target) {
                entries.push_back(make_entry('M', rel));
            }
        } else {
            bool changed = false;
            if (na.size != nb.size) {
                changed = true;
            } else if (na.mtime == nb.mtime) {
                changed = false;  // mtime과 크기가 같으면 내용도 같다고 본다(빠른 경로).
            } else {
                const fs::path pa = a_root / rel;
                const fs::path pb = b_root / rel;
                changed = fsops::read_file(pa) != fsops::read_file(pb);
            }
            if (changed) {
                Entry e = make_entry('M', rel);
                e.size_before = na.size;
                e.size_after = nb.size;
                entries.push_back(std::move(e));
            }
        }
        ++ai;
        ++bi;
    }
    return entries;
}

std::vector<Entry> diff_snapshots(const store::Root& root, const std::string& a_arg, const std::string& b_arg) {
    const store::Lock lock(root, false);

    struct Side {
        fs::path tree;
        std::vector<std::string> excluded;
    };
    auto resolve = [&](const std::string& arg) -> Side {
        if (arg == "current") {
            return Side{root.path, {}};
        }
        const std::optional<Meta> meta = store::find_snapshot_unlocked(root, arg);
        if (!meta.has_value()) {
            throw Error("스냅샷을 찾을 수 없습니다: " + arg);
        }
        return Side{root.snapshot_tree_dir(meta->id), meta->excluded};
    };

    const Side a = resolve(a_arg);
    const Side b = resolve(b_arg);

    std::vector<std::string> patterns = store::load_ignore(root).patterns();
    patterns.insert(patterns.end(), a.excluded.begin(), a.excluded.end());
    patterns.insert(patterns.end(), b.excluded.begin(), b.excluded.end());
    const IgnoreRules rules = IgnoreRules::parse_lines(patterns);

    return diff_trees(a.tree, b.tree, rules);
}

Summary summarize(const std::vector<Entry>& entries) {
    Summary s;
    for (const Entry& e : entries) {
        switch (e.status) {
            case 'A':
                ++s.added;
                break;
            case 'M':
                ++s.modified;
                break;
            case 'D':
                ++s.removed;
                break;
            default:
                break;
        }
    }
    return s;
}

std::string format_human(const std::vector<Entry>& entries) {
    std::string out;
    for (const Entry& e : entries) {
        if (e.status == 'M' && e.kind_change) {
            out += "M " + e.path + " (kind change)\n";
        } else if (e.status == 'M' && e.size_before.has_value() && e.size_after.has_value()) {
            out += "M " + e.path + " (" + std::to_string(*e.size_before) + " → " + std::to_string(*e.size_after) +
                   " bytes)\n";
        } else {
            out += std::string(1, e.status) + " " + e.path + "\n";
        }
    }
    return out;
}

std::string format_json(const std::vector<Entry>& entries) {
    nlohmann::json arr = nlohmann::json::array();
    for (const Entry& e : entries) {
        arr.push_back(nlohmann::json{{"status", std::string(1, e.status)},
                                     {"path", e.path},
                                     {"kind_change", e.kind_change}});
    }
    return arr.dump();
}

}  // namespace rewindfs::diff
