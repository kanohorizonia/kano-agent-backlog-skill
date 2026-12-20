#include "artifact_store.hpp"
#include "kano/backlog_core/frontmatter/canonical_store.hpp"
#include <kano_process.h>

#include <algorithm>
#include <vector>

namespace kano::backlog_ops::artifact {
namespace {

void manifest_ok(bool condition) {
    require(condition, "invalid_manifest", "Controlled manifest does not match its scope, locator or metadata.");
}

bool media_type(const std::string& value) {
    const auto slash = value.find('/');
    return slash != value.npos && slash > 0 && slash + 1 < value.size() &&
        value.find('/', slash + 1) == value.npos && value.size() <= 128 &&
        value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/!#$&^_+.-") == value.npos;
}

fs::path blob_directory(const Request& r, const Value& a) {
    const auto id = a["storage"]["blob_id"].asString();
    const auto item = a["item_id"].asString();
    manifest_ok(a["product"] == r.product && token(id) && safe_filename(id) &&
                token(item) && safe_filename(item));
    const auto kind = a["storage"]["kind"].asString();
    manifest_ok(kind == "controlled_blob" || (kind == "local_blob" && id.starts_with("blob-") &&
                digest(id.substr(5))));
    const auto path = kind == "local_blob" ? registry_root(r) / "blobs" / id :
        r.product_root / "artifacts" / item / "blobs" / id;
    check_path(path);
    return path;
}

Value validate_manifest(const std::string& bytes, const Value& a) {
    const auto m = parse_object(bytes, "invalid_manifest");
    const bool controlled = m["schema"] == "koa.artifact.blob.v1" && m["blob_id"] == m["artifact_id"];
    const bool staged_png = m["schema"] == "koa.book_note.staged_png.v1" && !m.isMember("blob_id") &&
        m["content_type"] == "image/png" && a["storage"]["kind"] == "controlled_blob";
    manifest_ok((controlled || staged_png) && m["product"] == a["product"] &&
                m["item_id"] == a["item_id"] && m["artifact_id"] == a["storage"]["blob_id"] &&
                m["payload_filename"] == "payload.bin" &&
                m["filename"].isString() && safe_filename(m["filename"].asString()) &&
                m["byte_count"].isUInt64() && m["byte_count"].asUInt64() <= max_payload &&
                m["sha256"].isString() && digest(m["sha256"].asString()) &&
                m["content_type"].isString() && media_type(m["content_type"].asString()));
    return m;
}

void verify_bytes(const std::string& bytes, const Value& expected_size, const Value& expected_hash) {
    require(expected_size.isUInt64() && bytes.size() == expected_size.asUInt64(),
            "size_mismatch", "Artifact byte count differs from the recorded size.");
    require(expected_hash == sha256_hex(bytes), "digest_mismatch", "Artifact SHA-256 verification failed.");
}

std::string unpack(const std::string& bytes, const Value& a) {
    if (a["storage"]["entry"].isNull()) return bytes;
    manifest_ok(a["source_media_type"] == "application/zip" &&
                a["storage"]["entry"] == a["filename"] && a["media_type"] == "text/html");
    return extract_html(bytes, a["filename"].asString());
}

std::string owner_uid(const Request& r) {
    const backlog_core::CanonicalStore store(r.product_root);
    const auto matches = store.find_item_paths_by_id(r.item_id);
    require(matches.size() == 1, "owner_not_unique", "Expected one canonical owner in the selected product.");
    check_path(matches.front());
    const auto item = store.read_metadata(matches.front());
    require(item.id == r.item_id && !item.uid.empty(), "owner_not_unique", "Owner has no canonical UID.");
    return item.uid;
}

// Content sharing is scoped to identical owner and manifest metadata. Two
// versions can share a blob without either one owning the other's protection.
std::string managed_id(const Value& a) {
    Value key(Json::arrayValue);
    for (const auto field : {"product", "item_id", "item_uid", "source_filename", "source_media_type", "sha256"})
        key.append(a[field]);
    return "blob-" + sha256_hex(encode(key));
}

std::string artifact_id(const Value& a) {
    Value identity(Json::arrayValue);
    for (const auto field : {"product", "item_uid", "family", "version", "kind", "source_filename",
                            "source_media_type", "filename", "sha256", "materialized_sha256"})
        identity.append(a[field]);
    return "art-" + sha256_hex(encode(identity));
}

// Probe only the two controlled files, only for explicit status. No network,
// shell, provider credentials, or repository paths enter a response.
std::string git_status(const fs::path& directory) {
    const auto path = directory.string();
    const auto git = [&](std::initializer_list<const char*> command) {
        std::vector<const char*> args;
#ifdef _WIN32
        args.push_back("git");
#endif
        args.insert(args.end(), {"--no-optional-locks", "--literal-pathspecs", "-C", path.c_str(),
                                "-c", "core.fsmonitor=false"});
        args.insert(args.end(), command);
        args.insert(args.end(), {"--", "manifest.json", "payload.bin"});
        KanoProcessOptions options{};
        options.executable = "git";
        options.argv = args.data();
        options.argv_count = args.size();
        options.mode = KANO_PROCESS_MODE_CAPTURE;
        options.timeout_ms = 3000;
        KanoProcessResult result{};
        const bool ok = kano_process_run_ex(&options, &result);
        const int code = ok && !result.timed_out ? result.exit_code : -1;
        kano_process_free_result(&result);
        return code;
    };
    const int tracked = git({"ls-files", "--error-unmatch"});
    if (tracked == 1) return "untracked";
    if (tracked != 0) return "unknown";
    const int changed = git({"diff", "--quiet", "--no-ext-diff", "--no-textconv", "HEAD"});
    return changed == 0 ? "committed" : changed == 1 ? "pending" : "unknown";
}

Value local_manifest(const Value& a) {
    Value m;
    m["schema"] = "koa.artifact.blob.v1";
    m["artifact_id"] = m["blob_id"] = a["storage"]["blob_id"];
    m["product"] = a["product"];
    m["item_id"] = a["item_id"];
    m["content_type"] = a["source_media_type"];
    m["filename"] = a["source_filename"];
    m["payload_filename"] = "payload.bin";
    m["byte_count"] = a["byte_count"];
    m["sha256"] = a["sha256"];
    m["source_kind"] = "managed_file";
    m["producer"] = "kano-backlog";
    m["retention_class"] = "rolling";
    m["payload_redacted"] = true;
    return m;
}

} // namespace

fs::path registry_root(const Request& r) {
    return r.product_root / "artifacts" / "registry.local";
}

void check_expected(const Request& r, const Value& a) {
    require((r.expected_sha256.empty() || a["sha256"] == r.expected_sha256) &&
            (r.expected_materialized_sha256.empty() || a["materialized_sha256"] == r.expected_materialized_sha256),
            "stale_artifact", "Expected digest does not match this immutable artifact.");
}

void validate_record(const Request& r, const Value& a) {
    require(a["schema"] == "kob.artifact.record.v1" && a["product"] == r.product &&
            token(a["family"].asString()) && token(a["version"].asString()) &&
            (a["channel"] == "candidate" || a["channel"] == "accepted") &&
            a["publication_sequence"].isInt64() && a["publication_sequence"].asInt64() > 0 &&
            a["pins"].isArray() && a["references"].isArray() && a["leases"].isArray() &&
            safe_filename(a["filename"].asString()) && safe_filename(a["source_filename"].asString()) &&
            digest(a["sha256"].asString()) && digest(a["materialized_sha256"].asString()) &&
            digest(a["storage"]["manifest_sha256"].asString()) && a["artifact_id"] == artifact_id(a) &&
            (a["storage"]["kind"] == "controlled_blob" ||
                (a["storage"]["kind"] == "local_blob" && a["storage"]["blob_id"] == managed_id(a))),
            "registry_error", "Invalid artifact identity or protection metadata.");
    for (const auto& lease : a["leases"])
        require(lease["expires_at_unix"].isInt64() && token(lease["lease_id"].asString()),
                "registry_error", "Invalid artifact lease.");
}

Publication prepare_publication(const Request& r) {
    require(token(r.item_id) && safe_filename(r.item_id) && token(r.family) && token(r.version) && token(r.kind),
            "invalid_argument", "Publication requires item ID, family, kind and artifact version.");
    Publication result;
    auto& a = result.record;
    a["schema"] = "kob.artifact.record.v1";
    a["product"] = r.product;
    a["item_id"] = r.item_id;
    a["item_uid"] = owner_uid(r);
    a["family"] = r.family;
    a["version"] = r.version;
    a["kind"] = r.kind;
    a["channel"] = "candidate";
    a["agent"] = r.agent;
    a["pins"] = a["references"] = a["leases"] = Value(Json::arrayValue);
    if (r.operation == "register") {
        require(token(r.blob_id) && safe_filename(r.blob_id), "invalid_argument", "Expected a controlled blob ID.");
        a["storage"]["kind"] = "controlled_blob";
        a["storage"]["blob_id"] = r.blob_id;
        const auto base = blob_directory(r, a);
        result.manifest = read_file(base / "manifest.json", 65536);
        const auto m = validate_manifest(result.manifest, a);
        a["source_filename"] = m["filename"];
        a["source_media_type"] = m["content_type"];
        a["sha256"] = m["sha256"];
        a["byte_count"] = m["byte_count"];
        result.payload = read_file(base / "payload.bin", max_payload);
        verify_bytes(result.payload, a["byte_count"], a["sha256"]);
    } else {
        const auto& inbox = r.inbox_name.empty() ? r.filename : r.inbox_name;
        require(safe_filename(inbox) && safe_filename(r.filename) && media_type(r.media_type), "invalid_argument",
                "Publish requires safe basenames and a media type.");
        result.payload = read_file(r.product_root / "artifacts" / "_incoming" / inbox, max_payload);
        a["source_filename"] = r.filename;
        a["source_media_type"] = r.media_type;
        a["sha256"] = sha256_hex(result.payload);
        a["byte_count"] = Json::UInt64(result.payload.size());
        a["storage"]["kind"] = "local_blob";
        a["storage"]["blob_id"] = managed_id(a);
        result.manifest = encode(local_manifest(a));
    }

    const bool html_zip = !r.entry.empty();
    require(!html_zip || (safe_filename(r.entry) && r.entry.ends_with(".html") &&
                          a["source_media_type"] == "application/zip"),
            "invalid_argument", "An entry must name a single HTML file inside a ZIP.");
    require(r.kind != "html-prototype" || html_zip || a["source_media_type"] == "text/html",
            "invalid_argument", "An HTML prototype requires named HTML or a ZIP entry.");
    a["storage"]["entry"] = html_zip ? Value(r.entry) : Value();
    a["storage"]["manifest_sha256"] = sha256_hex(result.manifest);
    a["filename"] = html_zip ? Value(r.entry) : a["source_filename"];
    a["media_type"] = html_zip ? Value("text/html") : a["source_media_type"];
    if (html_zip) {
        const auto content = unpack(result.payload, a);
        a["materialized_sha256"] = sha256_hex(content);
        a["materialized_byte_count"] = Json::UInt64(content.size());
    } else {
        a["materialized_sha256"] = a["sha256"];
        a["materialized_byte_count"] = a["byte_count"];
    }
    check_expected(r, a);
    a["artifact_id"] = artifact_id(a);
    return result;
}

void persist_blob(const Request& r, const Publication& p) {
    if (p.record["storage"]["kind"] != "local_blob") return;
    const auto directory = blob_directory(r, p.record);
    ensure_directory(directory);
    // The DB write lock serializes builders. After a crash the exact same
    // publish can finish an incomplete pair, but never replace different bytes.
    const auto publish = [&](const char* name, const std::string& bytes) {
        if (!fs::exists(directory / name)) write_new(directory, name, bytes);
        require(read_file(directory / name, bytes.size()) == bytes, "digest_mismatch",
                "Controlled storage disagrees with the publication.");
    };
    publish("payload.bin", p.payload);
    publish("manifest.json", p.manifest);
}

Value availability(const Request& r, const Value& a) {
    const auto directory = blob_directory(r, a);
    const auto present = [&](const auto& path) {
        check_path(path);
        return fs::is_regular_file(path);
    };
    Value status;
    status["local"] = present(directory / "manifest.json") && present(directory / "payload.bin")
        ? "present" : "missing";
    status["remote"] = "unknown";
    status["git"] = a["storage"]["kind"] == "local_blob" ? "excluded" : "unknown";
    if (r.operation == "status" && status["local"] == "present" && a["storage"]["kind"] == "controlled_blob")
        status["git"] = git_status(directory);
    return status;
}

std::string verified_content(const Request& r, const Value& a) {
    const auto directory = blob_directory(r, a);
    const auto manifest = read_file(directory / "manifest.json", 65536);
    const auto m = validate_manifest(manifest, a);
    manifest_ok(a["storage"]["manifest_sha256"] == sha256_hex(manifest) &&
                m["filename"] == a["source_filename"] && m["content_type"] == a["source_media_type"] &&
                m["byte_count"] == a["byte_count"] && m["sha256"] == a["sha256"] &&
                (a["storage"]["entry"].isString() || m["filename"] == a["filename"]));
    const auto bytes = read_file(directory / "payload.bin", max_payload);
    verify_bytes(bytes, a["byte_count"], a["sha256"]);
    auto output = unpack(bytes, a);
    verify_bytes(output, a["materialized_byte_count"], a["materialized_sha256"]);
    return output;
}

Value materialize(const Request& r, const Value& a) {
    require(!r.workspace.empty() && digest(r.expected_sha256), "invalid_argument",
            "Materialize requires an existing workspace and expected SHA-256.");
    // Windows absolute() resolves ".." eagerly. Reject it on the caller's
    // spelling first, before platform normalization hides the traversal.
    require(std::find(r.workspace.begin(), r.workspace.end(), "..") == r.workspace.end(),
            "unsafe_path", "Workspace may not traverse parent directories.");
    const auto workspace = fs::absolute(r.workspace);
    check_path(workspace);
    require(fs::is_directory(workspace), "unsafe_path", "Workspace must be an existing directory.");
    const auto store = r.product_root.parent_path().filename() == "products"
        ? r.product_root.parent_path() : r.product_root;
    for (auto ancestor = workspace; ancestor != ancestor.root_path(); ancestor = ancestor.parent_path())
        require(!fs::equivalent(ancestor, store), "unsafe_path",
                "Materialization must be outside the product store.");
    const auto output = verified_content(r, a);
    const auto filename = a["filename"].asString();
    write_new(workspace, filename, output);
    Value receipt;
    for (const auto field : {"artifact_id", "version", "filename", "sha256", "byte_count",
                            "materialized_sha256", "materialized_byte_count"})
        receipt[field] = a[field];
    receipt["relative_path"] = filename;
    receipt["outcome"] = "materialized";
    return receipt;
}

void reclaim_blob(const Request& r, const Value& tombstone) {
    const auto id = tombstone["pending_blob"].asString();
    manifest_ok(id.starts_with("blob-") && digest(id.substr(5)));
    const auto directory = registry_root(r) / "blobs" / id;
    const auto manifest = directory / "manifest.json";
    const auto payload = directory / "payload.bin";
    check_path(manifest);
    check_path(payload);
    // A retry after interruption may see only the manifest or an empty directory.
    if (fs::exists(manifest))
        manifest_ok(tombstone["manifest_sha256"] == sha256_hex(read_file(manifest, 65536)));
    if (fs::exists(payload)) {
        manifest_ok(fs::exists(manifest));
        verify_bytes(read_file(payload, max_payload), tombstone["byte_count"], tombstone["sha256"]);
        fs::remove(payload);
    }
    if (fs::exists(manifest)) fs::remove(manifest);
    if (fs::exists(directory) && fs::is_empty(directory)) fs::remove(directory);
}

} // namespace kano::backlog_ops::artifact
