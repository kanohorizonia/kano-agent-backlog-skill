#pragma once

#include "kano/backlog_ops/artifact/artifact_ops.hpp"
#include "kano/backlog_core/validation/sha256.hpp"

#include <json/json.h>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace kano::backlog_ops::artifact {

namespace fs = std::filesystem;
using kano::backlog_core::sha256_hex;
using Json::Value;

struct Failure : std::runtime_error {
    std::string code;
    Failure(std::string id, const char* message) : std::runtime_error(message), code(std::move(id)) {}
};

inline void require(bool ok, const char* code, const char* message) {
    if (!ok) throw Failure(code, message);
}

inline constexpr std::size_t max_payload = 32u * 1024 * 1024;
inline constexpr std::size_t max_output = 64u * 1024 * 1024;

bool token(std::string_view value);
bool safe_filename(std::string_view name);
bool digest(std::string_view value);
Value parse_object(const std::string& bytes, const char* code);
void check_path(const fs::path& path);
void ensure_directory(const fs::path& path);
std::string read_file(const fs::path& path, std::size_t limit);
void write_new(const fs::path& directory, const std::string& filename, const std::string& bytes);
std::string extract_html(const std::string& zip, const std::string& entry);

struct Publication {
    Value record;
    std::string payload;
    std::string manifest;
};

fs::path registry_root(const Request& request);
Publication prepare_publication(const Request& request);
void persist_blob(const Request& request, const Publication& publication);
Value availability(const Request& request, const Value& record);
std::string verified_content(const Request& request, const Value& record);
void validate_record(const Request& request, const Value& record);
void check_expected(const Request& request, const Value& record);
Value materialize(const Request& request, const Value& record);
void reclaim_blob(const Request& request, const Value& tombstone);

} // namespace kano::backlog_ops::artifact
