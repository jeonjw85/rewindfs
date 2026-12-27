#pragma once

#include <cstdint>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace rewindfs {

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct UsageError : Error {
    using Error::Error;
};

enum class SnapshotKind { Init, Manual, Pin, PreRun, Auto, PreRestore };

std::string to_string(SnapshotKind);
SnapshotKind snapshot_kind_from_string(const std::string&);  // unknown value -> Error

struct CommandInfo {
    std::vector<std::string> argv;
    std::optional<int> exit_code;
    std::optional<int> signal;
    std::optional<int64_t> duration_ms;
};

struct Meta {
    int schema = 1;
    std::string id;
    std::string created_at;
    SnapshotKind kind = SnapshotKind::Manual;
    std::string message;
    std::optional<std::string> pin;
    std::vector<std::string> excluded;
    std::optional<int> file_count;
    std::optional<CommandInfo> command;
};

struct RetentionConfig {
    int keep_recent = 20;
    int keep_hourly_hours = 24;
    int keep_daily_days = 7;
};

struct WatchConfig {
    int debounce_ms = 2000;
    int max_wait_ms = 30000;
};

struct Config {
    int schema = 1;
    int max_files = 200000;
    WatchConfig watch;
    RetentionConfig retention;
    bool auto_gc = true;
};

std::string meta_to_json(const Meta&);
Meta meta_from_json(const std::string&);  // schema != 1 -> Error

std::string config_to_json(const Config&);
Config config_from_json(const std::string&);  // schema != 1 -> Error

bool is_valid_pin_name(const std::string&);  // ^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$

struct SnapshotId {
    int64_t unix_seconds;
    std::string suffix;
};

std::optional<SnapshotId> parse_snapshot_id(const std::string&);  // format mismatch -> nullopt

std::string format_utc_compact(int64_t unix_seconds);             // "19700101T000000Z"
std::string format_iso8601_ms(int64_t unix_seconds, int millis);  // "1970-01-01T00:00:00.045Z"

std::string generate_snapshot_id(int64_t now_unix, const std::optional<std::string>& latest_id,
                                 std::mt19937_64& rng);

}  // namespace rewindfs
