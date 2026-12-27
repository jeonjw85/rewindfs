#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <rewind/types.hpp>

namespace rewindfs {

class IgnoreRules {
public:
    static IgnoreRules parse(const std::string& text);  // 실패 시 Error "<N>번째 줄: <이유>"
    static IgnoreRules parse_lines(const std::vector<std::string>& lines);
    static IgnoreRules empty();

    bool is_excluded(const std::string& rel_path, bool is_dir) const;
    bool is_under_excluded(const std::string& rel_path) const;
    bool may_contain_excluded(const std::string& rel_dir) const;
    const std::vector<std::string>& patterns() const;

private:
    struct Pattern {
        std::vector<std::string> segments;
        bool dir_only = false;
        std::string raw;
    };

    std::vector<Pattern> patterns_;
    std::vector<std::string> raw_patterns_;
};

IgnoreRules load_ignore_file(const std::filesystem::path& file);  // 파일 없으면 empty()
std::string default_rewindignore_text();

}  // namespace rewindfs
