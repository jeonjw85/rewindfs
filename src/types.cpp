#include <rewind/types.hpp>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <limits>
#include <nlohmann/json.hpp>

namespace rewindfs {

namespace {

using json = nlohmann::json;

std::tm utc_tm(int64_t unix_seconds) {
    std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm tm{};
#ifdef _WIN32
    if (gmtime_s(&tm, &t) != 0) {
        throw Error("timestamp out of range: " + std::to_string(unix_seconds));
    }
#else
    if (gmtime_r(&t, &tm) == nullptr) {
        throw Error("timestamp out of range: " + std::to_string(unix_seconds));
    }
#endif
    return tm;
}

const json& require_key(const json& obj, const char* key, const char* what) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        throw Error(std::string(what) + ": missing required key '" + key + "'");
    }
    return *it;
}

std::string require_string(const json& value, const char* what) {
    if (!value.is_string()) {
        throw Error(std::string(what) + " must be a string");
    }
    return value.get<std::string>();
}

int require_int(const json& value, const char* what) {
    if (!value.is_number_integer()) {
        throw Error(std::string(what) + " must be an integer");
    }
    int64_t v = value.get<int64_t>();
    if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) {
        throw Error(std::string(what) + " is out of range");
    }
    return static_cast<int>(v);
}

int64_t require_int64(const json& value, const char* what) {
    if (!value.is_number_integer()) {
        throw Error(std::string(what) + " must be an integer");
    }
    return value.get<int64_t>();
}

std::optional<int> optional_int(const json& obj, const char* key, const char* what) {
    auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) {
        return std::nullopt;
    }
    return require_int(*it, what);
}

std::optional<int64_t> optional_int64(const json& obj, const char* key, const char* what) {
    auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) {
        return std::nullopt;
    }
    return require_int64(*it, what);
}

bool is_ascii_alnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_lower_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

}  // namespace

std::string to_string(SnapshotKind kind) {
    switch (kind) {
        case SnapshotKind::Init:
            return "init";
        case SnapshotKind::Manual:
            return "manual";
        case SnapshotKind::Pin:
            return "pin";
        case SnapshotKind::PreRun:
            return "pre-run";
        case SnapshotKind::Auto:
            return "auto";
        case SnapshotKind::PreRestore:
            return "pre-restore";
    }
    throw Error("unknown snapshot kind");
}

SnapshotKind snapshot_kind_from_string(const std::string& s) {
    if (s == "init") return SnapshotKind::Init;
    if (s == "manual") return SnapshotKind::Manual;
    if (s == "pin") return SnapshotKind::Pin;
    if (s == "pre-run") return SnapshotKind::PreRun;
    if (s == "auto") return SnapshotKind::Auto;
    if (s == "pre-restore") return SnapshotKind::PreRestore;
    throw Error("unknown snapshot kind: " + s);
}

std::string meta_to_json(const Meta& m) {
    json command = nullptr;
    if (m.command.has_value()) {
        command = json{
            {"argv", m.command->argv},
            {"exit_code", m.command->exit_code.has_value() ? json(*m.command->exit_code) : json(nullptr)},
            {"signal", m.command->signal.has_value() ? json(*m.command->signal) : json(nullptr)},
            {"duration_ms", m.command->duration_ms.has_value() ? json(*m.command->duration_ms) : json(nullptr)},
        };
    }
    json j{
        {"schema", m.schema},
        {"id", m.id},
        {"created_at", m.created_at},
        {"kind", to_string(m.kind)},
        {"message", m.message},
        {"pin", m.pin.has_value() ? json(*m.pin) : json(nullptr)},
        {"excluded", m.excluded},
        {"file_count", m.file_count.has_value() ? json(*m.file_count) : json(nullptr)},
        {"command", std::move(command)},
    };
    return j.dump();
}

Meta meta_from_json(const std::string& text) {
    try {
        json j = json::parse(text);
        if (!j.is_object()) {
            throw Error("meta json must be an object");
        }

        const json& schema_val = require_key(j, "schema", "meta");
        int schema = require_int(schema_val, "meta.schema");
        if (schema != 1) {
            throw Error("unsupported meta schema: " + std::to_string(schema));
        }

        Meta m;
        m.schema = schema;
        m.id = require_string(require_key(j, "id", "meta"), "meta.id");
        m.created_at = require_string(require_key(j, "created_at", "meta"), "meta.created_at");
        m.kind = snapshot_kind_from_string(
            require_string(require_key(j, "kind", "meta"), "meta.kind"));
        m.message = require_string(require_key(j, "message", "meta"), "meta.message");

        if (auto it = j.find("pin"); it != j.end() && !it->is_null()) {
            if (!it->is_string()) {
                throw Error("meta.pin must be a string or null");
            }
            m.pin = it->get<std::string>();
        }

        const json& excluded = require_key(j, "excluded", "meta");
        if (!excluded.is_array()) {
            throw Error("meta.excluded must be an array");
        }
        for (const auto& item : excluded) {
            if (!item.is_string()) {
                throw Error("meta.excluded entries must be strings");
            }
            m.excluded.push_back(item.get<std::string>());
        }

        auto file_count = optional_int(j, "file_count", "meta.file_count");
        m.file_count = file_count;

        if (auto it = j.find("command"); it != j.end() && !it->is_null()) {
            if (!it->is_object()) {
                throw Error("meta.command must be an object or null");
            }
            const json& cmd = *it;
            CommandInfo info;
            const json& argv = require_key(cmd, "argv", "meta.command");
            if (!argv.is_array()) {
                throw Error("meta.command.argv must be an array");
            }
            for (const auto& arg : argv) {
                if (!arg.is_string()) {
                    throw Error("meta.command.argv entries must be strings");
                }
                info.argv.push_back(arg.get<std::string>());
            }
            info.exit_code = optional_int(cmd, "exit_code", "meta.command.exit_code");
            info.signal = optional_int(cmd, "signal", "meta.command.signal");
            info.duration_ms = optional_int64(cmd, "duration_ms", "meta.command.duration_ms");
            m.command = std::move(info);
        }

        return m;
    } catch (const json::exception& e) {
        throw Error(std::string("invalid meta json: ") + e.what());
    }
}

std::string config_to_json(const Config& c) {
    json j{
        {"schema", c.schema},
        {"max_files", c.max_files},
        {"watch",
         {
             {"debounce_ms", c.watch.debounce_ms},
             {"max_wait_ms", c.watch.max_wait_ms},
         }},
        {"retention",
         {
             {"keep_recent", c.retention.keep_recent},
             {"keep_hourly_hours", c.retention.keep_hourly_hours},
             {"keep_daily_days", c.retention.keep_daily_days},
         }},
        {"auto_gc", c.auto_gc},
    };
    return j.dump();
}

Config config_from_json(const std::string& text) {
    try {
        json j = json::parse(text);
        if (!j.is_object()) {
            throw Error("config json must be an object");
        }

        Config c;
        if (auto it = j.find("schema"); it != j.end()) {
            int schema = require_int(*it, "config.schema");
            if (schema != 1) {
                throw Error("unsupported config schema: " + std::to_string(schema));
            }
            c.schema = schema;
        }

        if (auto it = j.find("max_files"); it != j.end()) {
            c.max_files = require_int(*it, "config.max_files");
        }

        if (auto it = j.find("auto_gc"); it != j.end()) {
            if (!it->is_boolean()) {
                throw Error("config.auto_gc must be a boolean");
            }
            c.auto_gc = it->get<bool>();
        }

        if (auto it = j.find("watch"); it != j.end()) {
            if (!it->is_object()) {
                throw Error("config.watch must be an object");
            }
            if (auto v = it->find("debounce_ms"); v != it->end()) {
                c.watch.debounce_ms = require_int(*v, "config.watch.debounce_ms");
            }
            if (auto v = it->find("max_wait_ms"); v != it->end()) {
                c.watch.max_wait_ms = require_int(*v, "config.watch.max_wait_ms");
            }
        }

        if (auto it = j.find("retention"); it != j.end()) {
            if (!it->is_object()) {
                throw Error("config.retention must be an object");
            }
            if (auto v = it->find("keep_recent"); v != it->end()) {
                c.retention.keep_recent = require_int(*v, "config.retention.keep_recent");
            }
            if (auto v = it->find("keep_hourly_hours"); v != it->end()) {
                c.retention.keep_hourly_hours = require_int(*v, "config.retention.keep_hourly_hours");
            }
            if (auto v = it->find("keep_daily_days"); v != it->end()) {
                c.retention.keep_daily_days = require_int(*v, "config.retention.keep_daily_days");
            }
        }

        return c;
    } catch (const json::exception& e) {
        throw Error(std::string("invalid config json: ") + e.what());
    }
}

bool is_valid_pin_name(const std::string& name) {
    if (name.empty() || name.size() > 64) {
        return false;
    }
    if (!is_ascii_alnum(name[0])) {
        return false;
    }
    for (size_t i = 1; i < name.size(); ++i) {
        char c = name[i];
        if (!is_ascii_alnum(c) && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

std::string format_utc_compact(int64_t unix_seconds) {
    std::tm tm = utc_tm(unix_seconds);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02dT%02d%02d%02dZ", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::string format_iso8601_ms(int64_t unix_seconds, int millis) {
    std::tm tm = utc_tm(unix_seconds);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, millis);
    return buf;
}

std::optional<SnapshotId> parse_snapshot_id(const std::string& id) {
    if (id.size() != 21 || id[8] != 'T' || id[15] != 'Z' || id[16] != '-') {
        return std::nullopt;
    }
    auto digits = [&](size_t pos, size_t len) {
        for (size_t i = pos; i < pos + len; ++i) {
            if (!is_ascii_digit(id[i])) {
                return false;
            }
        }
        return true;
    };
    if (!digits(0, 8) || !digits(9, 6)) {
        return std::nullopt;
    }
    for (size_t i = 17; i < 21; ++i) {
        if (!is_lower_hex(id[i])) {
            return std::nullopt;
        }
    }

    auto num = [&](size_t pos, size_t len) {
        int value = 0;
        for (size_t i = pos; i < pos + len; ++i) {
            value = value * 10 + (id[i] - '0');
        }
        return value;
    };

    std::tm tm{};
    tm.tm_year = num(0, 4) - 1900;
    tm.tm_mon = num(4, 2) - 1;
    tm.tm_mday = num(6, 2);
    tm.tm_hour = num(9, 2);
    tm.tm_min = num(11, 2);
    tm.tm_sec = num(13, 2);
    tm.tm_isdst = 0;

#ifdef _WIN32
    std::time_t t = _mkgmtime(&tm);
#else
    std::time_t t = timegm(&tm);
#endif
    if (t == static_cast<std::time_t>(-1)) {
        return std::nullopt;
    }
    int64_t unix_seconds = static_cast<int64_t>(t);
    try {
        if (format_utc_compact(unix_seconds) != id.substr(0, 16)) {
            return std::nullopt;
        }
    } catch (const Error&) {
        return std::nullopt;
    }

    SnapshotId out;
    out.unix_seconds = unix_seconds;
    out.suffix = id.substr(17, 4);
    return out;
}

std::string generate_snapshot_id(int64_t now_unix, const std::optional<std::string>& latest_id,
                                 std::mt19937_64& rng) {
    int64_t ts = now_unix;
    if (latest_id.has_value()) {
        if (auto latest = parse_snapshot_id(*latest_id);
            latest.has_value() && latest->unix_seconds >= now_unix) {
            ts = latest->unix_seconds + 1;
        }
    }

    std::uniform_int_distribution<uint32_t> dist(0, 0xffff);
    uint32_t r = dist(rng);
    char suffix[8];
    std::snprintf(suffix, sizeof(suffix), "%04x", static_cast<unsigned>(r));
    return format_utc_compact(ts) + "-" + suffix;
}

}  // namespace rewindfs
