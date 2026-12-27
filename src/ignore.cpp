#include <rewind/ignore.hpp>

#include <fstream>
#include <sstream>

namespace rewindfs {

namespace {

bool is_space_char(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string trim(const std::string& s) {
    size_t begin = 0;
    while (begin < s.size() && is_space_char(s[begin])) {
        ++begin;
    }
    size_t end = s.size();
    while (end > begin && is_space_char(s[end - 1])) {
        --end;
    }
    return s.substr(begin, end - begin);
}

bool starts_with(const std::string& s, const char* prefix) {
    const std::string p(prefix);
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> segments;
    if (path.empty()) {
        return segments;
    }
    size_t start = 0;
    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        if (slash == std::string::npos) {
            slash = path.size();
        }
        if (slash > start) {
            segments.push_back(path.substr(start, slash - start));
        }
        if (slash == path.size()) {
            break;
        }
        start = slash + 1;
    }
    return segments;
}

bool glob_match(const std::string& pattern, const std::string& text) {
    size_t p = 0;
    size_t t = 0;
    size_t star = std::string::npos;
    size_t star_text = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            star_text = t;
        } else if (p < pattern.size() && pattern[p] == text[t]) {
            ++p;
            ++t;
        } else if (star != std::string::npos) {
            p = star + 1;
            t = ++star_text;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

std::string line_error(size_t line_number, const std::string& reason) {
    return std::to_string(line_number) + "번째 줄: " + reason;
}

}  // namespace

IgnoreRules IgnoreRules::empty() {
    return IgnoreRules{};
}

IgnoreRules IgnoreRules::parse(const std::string& text) {
    std::vector<std::string> lines;
    std::string current;
    for (char c : text) {
        if (c == '\n') {
            lines.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        lines.push_back(current);
    }
    return parse_lines(lines);
}

IgnoreRules IgnoreRules::parse_lines(const std::vector<std::string>& lines) {
    IgnoreRules rules;
    for (size_t i = 0; i < lines.size(); ++i) {
        const size_t line_number = i + 1;
        const std::string raw = trim(lines[i]);
        if (raw.empty() || raw[0] == '#') {
            continue;
        }
        if (raw[0] == '!') {
            throw Error(line_error(line_number, "부정 패턴(!)은 지원되지 않습니다"));
        }

        Pattern pattern;
        std::string normalized = raw;
        while (true) {
            if (starts_with(normalized, "/")) {
                normalized.erase(0, 1);
            } else if (starts_with(normalized, "./")) {
                normalized.erase(0, 2);
            } else {
                break;
            }
        }
        pattern.raw = normalized;
        if (!normalized.empty() && normalized.back() == '/') {
            pattern.dir_only = true;
            normalized.pop_back();
        }
        if (normalized.empty()) {
            throw Error(line_error(line_number, "빈 패턴은 사용할 수 없습니다"));
        }

        size_t start = 0;
        while (true) {
            const size_t slash = normalized.find('/', start);
            std::string seg = normalized.substr(
                start, slash == std::string::npos ? std::string::npos : slash - start);
            if (seg.empty()) {
                throw Error(line_error(line_number, "빈 세그먼트는 사용할 수 없습니다"));
            }
            pattern.segments.push_back(std::move(seg));
            if (slash == std::string::npos) {
                break;
            }
            start = slash + 1;
        }

        for (const auto& seg : pattern.segments) {
            if (seg == "..") {
                throw Error(line_error(line_number, "'..' 세그먼트는 지원되지 않습니다"));
            }
            if (seg.find("**") != std::string::npos) {
                throw Error(line_error(line_number, "'**'는 지원되지 않습니다"));
            }
        }
        rules.raw_patterns_.push_back(pattern.raw);
        rules.patterns_.push_back(std::move(pattern));
    }
    return rules;
}

bool IgnoreRules::is_excluded(const std::string& rel_path, bool is_dir) const {
    const std::vector<std::string> segments = split_path(rel_path);
    if (segments.empty()) {
        return false;
    }
    if (segments.front() == ".rewind") {
        return true;
    }
    for (const auto& pattern : patterns_) {
        const size_t pattern_len = pattern.segments.size();
        if (pattern_len == 0 || pattern_len > segments.size()) {
            continue;
        }
        const size_t last = pattern_len - 1;
        const bool prefix_is_dir = (last + 1 < segments.size()) ? true : is_dir;
        if (pattern.dir_only && !prefix_is_dir) {
            continue;
        }
        bool matched = true;
        for (size_t j = 0; j < pattern_len; ++j) {
            if (!glob_match(pattern.segments[j], segments[j])) {
                matched = false;
                break;
            }
        }
        if (matched) {
            return true;
        }
    }
    return false;
}

bool IgnoreRules::is_under_excluded(const std::string& rel_path) const {
    return is_excluded(rel_path, true) || is_excluded(rel_path, false);
}

bool IgnoreRules::may_contain_excluded(const std::string& rel_dir) const {
    const std::vector<std::string> rel_segments = split_path(rel_dir);
    for (const auto& pattern : patterns_) {
        if (pattern.segments.size() <= rel_segments.size()) {
            continue;
        }
        bool compatible = true;
        for (size_t j = 0; j < rel_segments.size(); ++j) {
            if (!glob_match(pattern.segments[j], rel_segments[j])) {
                compatible = false;
                break;
            }
        }
        if (compatible) {
            return true;
        }
    }
    return false;
}

const std::vector<std::string>& IgnoreRules::patterns() const {
    return raw_patterns_;
}

IgnoreRules load_ignore_file(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) {
        if (ec) {
            throw Error("ignore 파일을 확인할 수 없습니다: " + file.string());
        }
        return IgnoreRules::empty();
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        throw Error("ignore 파일을 읽을 수 없습니다: " + file.string());
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    if (in.bad()) {
        throw Error("ignore 파일을 읽을 수 없습니다: " + file.string());
    }
    return IgnoreRules::parse(buffer.str());
}

std::string default_rewindignore_text() {
    return "# rewindfs: 스냅샷에서 제외되고, 전체 복원 시에도 건드리지 않는다.\n"
           ".git/\n"
           "node_modules/\n"
           "target/\n"
           "build/\n"
           "dist/\n"
           ".cache/\n"
           "__pycache__/\n"
           ".venv/\n";
}

}  // namespace rewindfs
