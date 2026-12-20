#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace Json { class Value; }

namespace kano::backlog_ops::artifact {

// product_root is a resolved KOB binding. No payload or manifest path is caller supplied.
struct Request {
    std::filesystem::path product_root;
    std::string product, operation, agent;
    std::string item_id, family, version, kind, channel, filename, artifact_id, query;
    std::string blob_id, entry, media_type, inbox_name, expected_sha256, expected_materialized_sha256;
    std::string reference, holder, lease_id, plan_hash;
    std::filesystem::path workspace;
    int keep_last = 0; // unset: inherit the family policy
    int ttl_seconds = 0;
    int limit = 50;
    std::int64_t before_sequence = 0;
    bool confirm = false;
};

// Returns a kob.artifact.v1 envelope, including for rejected requests.
Json::Value execute(const Request& request);
Json::Value error(const std::string& operation, const std::string& code, const std::string& message);
std::string encode(const Json::Value& value);

} // namespace kano::backlog_ops::artifact
