#include "artifact_store.hpp"

#include <sqlite3.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <vector>
#include <sstream>
#include <utility>

namespace kano::backlog_ops::artifact {
namespace {

using Clock = std::chrono::system_clock;

auto now_seconds() {
    return static_cast<Json::Int64>(std::chrono::duration_cast<std::chrono::seconds>(
        Clock::now().time_since_epoch()).count());
}

void check_sql(int result) {
    if (result == SQLITE_BUSY || result == SQLITE_LOCKED)
        throw Failure("registry_busy", "Registry transaction timed out. Retry the request.");
    require(result == SQLITE_OK, "registry_error", "Cannot read or update the artifact registry.");
}

class Query {
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt_{nullptr, sqlite3_finalize};
public:
    Query(sqlite3* db, const char* sql, std::initializer_list<std::string> args = {}) {
        sqlite3_stmt* stmt = nullptr;
        check_sql(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr));
        stmt_.reset(stmt);
        int index = 1;
        for (const auto& arg : args)
            check_sql(sqlite3_bind_text(stmt, index++, arg.data(), static_cast<int>(arg.size()), SQLITE_TRANSIENT));
    }
    bool step() {
        const auto result = sqlite3_step(stmt_.get());
        if (result == SQLITE_ROW) return true;
        if (result != SQLITE_DONE) check_sql(result);
        return false;
    }
    std::string text(int i) const {
        const auto* data = sqlite3_column_text(stmt_.get(), i);
        return data ? reinterpret_cast<const char*>(data) : "";
    }
    Json::Int64 number(int i) const { return sqlite3_column_int64(stmt_.get(), i); }
};

class Registry {
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db_{nullptr, sqlite3_close_v2};
    const Request& request_;
public:
    explicit Registry(const Request& r, bool create) : request_(r) {
        const auto root = registry_root(r);
        const auto path = root / "registry.sqlite3";
        check_path(path);
        const bool persistent = create || fs::exists(path);
        if (persistent) {
            if (create) ensure_directory(root);
            for (const auto* suffix : {"", "-wal", "-shm", "-journal"}) {
                const auto file = fs::path(path).concat(suffix);
                check_path(file);
                std::error_code ec;
                // Another connection can unlink its rollback journal before
                // this connection acquires the transaction lock.
                require(!fs::exists(file) || (fs::is_regular_file(file, ec) && fs::hard_link_count(file, ec) == 1)
                        || !fs::exists(file),
                        "unsafe_path", "Registry files must be regular and unlinked.");
            }
        }
        const auto native = path.u8string();
        sqlite3* db = nullptr;
        const auto rc = sqlite3_open_v2(persistent ? reinterpret_cast<const char*>(native.c_str()) : ":memory:",
            &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW, nullptr);
        db_.reset(db);
        check_sql(rc);
        check_sql(sqlite3_busy_timeout(db, 15000));
        run("PRAGMA trusted_schema=OFF");
        run("BEGIN IMMEDIATE");
        const auto schema = scalar("PRAGMA user_version");
        require(schema == 0 || schema == 1, "unsupported_registry", "Unsupported artifact registry version.");
        if (!schema) {
            run("CREATE TABLE scope(product TEXT PRIMARY KEY)");
            run("INSERT INTO scope VALUES(?)", {r.product});
            run("CREATE TABLE families(name TEXT PRIMARY KEY, keep_last INTEGER NOT NULL DEFAULT 3,"
                " revision INTEGER NOT NULL DEFAULT 0)");
            run("CREATE TABLE artifacts(seq INTEGER PRIMARY KEY AUTOINCREMENT, id TEXT UNIQUE NOT NULL,"
                " family TEXT NOT NULL, version TEXT NOT NULL, blob TEXT NOT NULL, record TEXT NOT NULL,"
                " retired_by TEXT, UNIQUE(family,version))");
            run("CREATE INDEX live_family ON artifacts(family, seq DESC) WHERE retired_by IS NULL");
            run("CREATE INDEX blob_owners ON artifacts(blob) WHERE retired_by IS NULL");
            run("CREATE INDEX retirement ON artifacts(retired_by) WHERE retired_by IS NOT NULL");
            run("PRAGMA user_version=1");
        }
        require(scalar("SELECT count(*) FROM scope WHERE product=?", {r.product}) == 1,
                "scope_mismatch", "Registry belongs to a different product.");
        if (persistent && create) {
            const auto ignore = root / ".gitignore";
            if (!fs::exists(ignore)) write_new(root, ".gitignore", "*\n");
            require(read_file(ignore, 16) == "*\n", "registry_error", "Local registry exclusion is missing.");
        }
    }

    Query query(const char* sql, std::initializer_list<std::string> args = {}) {
        return Query(db_.get(), sql, args);
    }

    void run(const char* sql, std::initializer_list<std::string> args = {}) {
        auto q = query(sql, args);
        while (q.step()) {}
    }

    Json::Int64 scalar(const char* sql, std::initializer_list<std::string> args = {}) {
        auto q = query(sql, args);
        return q.step() ? q.number(0) : 0;
    }

    int keep(const std::string& family) {
        const auto count = scalar("SELECT keep_last FROM families WHERE name=?", {family});
        return count ? static_cast<int>(count) : 3;
    }

    Json::Int64 revision(const std::string& family) {
        return scalar("SELECT revision FROM families WHERE name=?", {family});
    }

    void advance(const std::string& family) {
        run("UPDATE families SET revision=revision+1 WHERE name=?", {family});
    }

    void save(const Value& a) {
        validate_record(request_, a);
        run("UPDATE artifacts SET record=? WHERE id=? AND retired_by IS NULL",
            {encode(a), a["artifact_id"].asString()});
    }

    Value read(const Query& q) const {
        const auto a = parse_object(q.text(0), "registry_error");
        validate_record(request_, a);
        require(a["artifact_id"] == q.text(1) && a["family"] == q.text(2) && a["version"] == q.text(3) &&
                a["storage"]["blob_id"] == q.text(4) && a["publication_sequence"].asInt64() == q.number(5),
                "registry_error", "Artifact record disagrees with its index.");
        return a;
    }

    Value exact(const std::string& id) {
        auto q = query("SELECT record,id,family,version,blob,seq,retired_by FROM artifacts WHERE id=?", {id});
        require(q.step(), "not_found", "Artifact is not registered in this product.");
        require(q.text(6).empty(), "artifact_retired", "Artifact has been retired.");
        return read(q);
    }

    Value retirement(const std::string& id) {
        auto q = query("SELECT record,family,version,seq,retired_by FROM artifacts WHERE id=? AND retired_by IS NOT NULL", {id});
        if (!q.step()) return {};
        auto evidence = parse_object(q.text(0), "registry_error");
        evidence["cleanup_pending"] = !evidence["pending_blob"].isNull();
        for (const auto* key : {"manifest_sha256", "pending_blob", "byte_count", "selection"}) evidence.removeMember(key);
        evidence["artifact_id"] = id;
        evidence["product"] = request_.product;
        evidence["family"] = q.text(1);
        evidence["version"] = q.text(2);
        evidence["publication_sequence"] = q.number(3);
        evidence["plan_hash"] = q.text(4);
        return evidence;
    }

    // SQLite rolls back an unfinished transaction on close. All reads which
    // depend on protection or payload availability stay inside the same lock.
    void commit() { run("COMMIT"); }
};

Value live_leases(const Value& a, Json::Int64 now) {
    Value leases(Json::arrayValue);
    for (const auto& l : a["leases"])
        if (l["expires_at_unix"].asInt64() > now) leases.append(l);
    return leases;
}

Value describe(Registry& db, const Request& r, Value a, Json::Int64 now) {
    a["leases"] = live_leases(a, now);
    a["publication"] = availability(r, a);
    a["retention"]["policy"] = a["channel"] == "accepted" ? "protected" : "rolling";
    a["retention"]["keep_last"] = db.keep(a["family"].asString());
    return a;
}

std::string fold(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 'a' - 'A');
    return text;
}

bool matches(const Request& r, const Value& a) {
    if ((!r.item_id.empty() && a["item_id"] != r.item_id && a["item_uid"] != r.item_id) ||
        (!r.artifact_id.empty() && a["artifact_id"] != r.artifact_id) ||
        (!r.kind.empty() && a["kind"] != r.kind) ||
        (!r.version.empty() && a["version"] != r.version) ||
        (!r.channel.empty() && a["channel"] != r.channel) ||
        (!r.filename.empty() && a["filename"] != r.filename && a["source_filename"] != r.filename) ||
        (r.before_sequence > 0 && a["publication_sequence"].asInt64() >= r.before_sequence)) return false;
    if (r.query.empty()) return true;
    std::string fields;
    for (const auto field : {"item_id", "item_uid", "family", "version", "kind", "channel",
                             "filename", "source_filename", "artifact_id", "media_type"})
        fields += fold(a[field].asString()) + "\n";
    std::istringstream terms(fold(r.query));
    for (std::string term; terms >> term;)
        if (fields.find(term) == std::string::npos) return false;
    return true;
}

Query active(Registry& db, const std::string& family) {
    return family.empty()
        ? db.query("SELECT record,id,family,version,blob,seq FROM artifacts WHERE retired_by IS NULL ORDER BY seq DESC")
        : db.query("SELECT record,id,family,version,blob,seq FROM artifacts WHERE family=? AND retired_by IS NULL ORDER BY seq DESC", {family});
}

void discover(Registry& db, const Request& r, Value& out, Json::Int64 now) {
    const bool resolve = r.operation == "resolve";
    require(r.limit > 0 && r.limit <= 200 && r.before_sequence >= 0 && r.query.size() <= 512 &&
            (r.channel.empty() || r.channel == "candidate" || r.channel == "accepted"),
            "invalid_argument", "Expected valid pagination, search terms and lifecycle channel.");
    auto q = !r.artifact_id.empty()
        ? db.query("SELECT record,id,family,version,blob,seq FROM artifacts WHERE id=? AND retired_by IS NULL",
                   {r.artifact_id})
        : active(db, r.family);
    Value selected;
    if (!resolve) {
        out["artifacts"] = Value(Json::arrayValue);
        out["next_before_sequence"] = Value();
    }
    while (q.step()) {
        auto a = db.read(q);
        if ((!r.family.empty() && a["family"] != r.family) || !matches(r, a)) continue;
        if (!resolve) {
            auto& rows = out["artifacts"];
            if (rows.size() == static_cast<unsigned>(r.limit)) {
                out["next_before_sequence"] = rows[rows.size() - 1]["publication_sequence"];
                break;
            }
            rows.append(describe(db, r, a, now));
            continue;
        }
        if (r.channel.empty() && r.version.empty() && r.artifact_id.empty() && a["channel"] != "candidate")
            continue;
        require(selected.isNull() || a["family"] == selected["family"], "ambiguous_artifact",
                "More than one family matches. Supply the exact family.");
        if (selected.isNull() || (r.channel == "accepted" &&
            a["promotion_revision"].asInt64() > selected["promotion_revision"].asInt64())) selected = a;
        if (!r.family.empty() && r.channel != "accepted") break;
    }
    if (resolve) {
        if (selected.isNull() && r.channel == "accepted")
            throw Failure("no_baseline", "No accepted baseline matches the selection.");
        require(!selected.isNull(), "not_found", "No artifact matches the selection.");
        check_expected(r, selected);
        out["artifact"] = describe(db, r, selected, now);
    }
}

Value publish(Registry& db, const Request& r, Json::Int64 now) {
    auto publication = prepare_publication(r);
    auto& a = publication.record;
    const auto id = a["artifact_id"].asString();
    {
        auto prior = db.query("SELECT id, retired_by FROM artifacts WHERE family=? AND version=?",
                              {r.family, r.version});
        if (prior.step()) {
            require(prior.text(1).empty(), "artifact_retired", "Retired versions cannot be reused.");
            require(prior.text(0) == id, "version_conflict", "This family version already identifies different content.");
            const auto existing = db.exact(id);
            require(existing["storage"] == a["storage"], "version_conflict", "This version already has another locator.");
            persist_blob(r, publication);
            return existing;
        }
    }
    db.run("INSERT OR IGNORE INTO families(name) VALUES(?)", {r.family});
    if (r.keep_last)
        db.run("UPDATE families SET keep_last=? WHERE name=?", {std::to_string(r.keep_last), r.family});
    db.run("INSERT INTO artifacts(id,family,version,blob,record) VALUES(?,?,?,?,'{}')",
           {id, r.family, r.version, a["storage"]["blob_id"].asString()});
    a["publication_sequence"] = db.scalar("SELECT last_insert_rowid()");
    a["published_at_unix"] = now;
    persist_blob(r, publication);
    db.save(a);
    db.advance(r.family);
    return a;
}

void update_protection(Registry& db, const Request& r, Value& a, Value& out, Json::Int64 now) {
    const auto family = a["family"].asString();
    const auto& op = r.operation;
    a["leases"] = live_leases(a, now);
    if (op == "promote") {
        static_cast<void>(verified_content(r, a));
        if (a["channel"] == "accepted") return;
        a["channel"] = "accepted";
        a["promotion_revision"] = db.revision(family) + 1;
        a["accepted_by"] = r.agent;
    } else if (op == "pin" || op == "unpin" || op == "reference.add" || op == "reference.remove") {
        require(token(r.reference), "invalid_argument", "A named protection reference is required.");
        auto& keys = a[op == "pin" || op == "unpin" ? "pins" : "references"];
        const bool add = op == "pin" || op == "reference.add";
        const auto found = std::find(keys.begin(), keys.end(), Value(r.reference));
        if (found == keys.end()) {
            require(add, "reference_not_found", "No matching protection exists.");
            keys.append(r.reference);
        } else if (!add) {
            const auto index = static_cast<Json::ArrayIndex>(std::distance(keys.begin(), found));
            keys.removeIndex(index, nullptr);
        } else return;
    } else if (op == "lease.acquire") {
        require(token(r.holder) && r.ttl_seconds > 0 && r.ttl_seconds <= 86400, "invalid_argument",
                "Lease requires a holder and a TTL of 1 to 86400 seconds.");
        static_cast<void>(verified_content(r, a));
        std::string nonce(32, '\0');
        sqlite3_randomness(static_cast<int>(nonce.size()), nonce.data());
        Value lease;
        lease["lease_id"] = "lease-" + sha256_hex(nonce);
        lease["holder"] = r.holder;
        // Never shorten a lease by rounding the start down to a second.
        lease["expires_at_unix"] = static_cast<Json::Int64>(
            std::chrono::ceil<std::chrono::seconds>(Clock::now().time_since_epoch()).count()) + r.ttl_seconds;
        a["leases"].append(lease);
        out["lease"] = lease;
    } else if (op == "lease.release") {
        auto& leases = a["leases"];
        Json::ArrayIndex index = 0;
        while (index < leases.size() && leases[index]["lease_id"] != r.lease_id) ++index;
        require(index < leases.size(), "lease_not_found", "No such active lease on this artifact.");
        leases.removeIndex(index, nullptr);
    } else {
        throw Failure("invalid_argument", "Unknown artifact operation.");
    }
    db.save(a);
    db.advance(family);
}

Value plan_retention(Registry& db, const Request& r, Json::Int64 now) {
    Value plan;
    const auto keep = db.keep(r.family);
    plan["product"] = r.product;
    plan["family"] = r.family;
    plan["artifact_id"] = r.artifact_id;
    plan["revision"] = db.revision(r.family);
    plan["keep_last"] = keep;
    plan["entries"] = plan["eligible_ids"] = Value(Json::arrayValue);
    auto q = active(db, r.family);
    int rolling = 0;
    while (q.step()) {
        const auto a = db.read(q);
        Value row;
        for (const auto field : {"artifact_id", "version", "publication_sequence", "sha256",
                                 "byte_count", "channel", "pins", "references"})
            row[field] = a[field];
        row["leases"] = live_leases(a, now);
        auto& reasons = row["reasons"];
        if (a["channel"] == "accepted") reasons.append("accepted_baseline");
        if (!a["pins"].empty()) reasons.append("pinned");
        if (!a["references"].empty()) reasons.append("durable_reference");
        if (!row["leases"].empty()) reasons.append("active_lease");
        if (a["storage"]["kind"] != "local_blob") reasons.append("external_blob");
        if (reasons.empty() && ++rolling <= keep) reasons.append("keep_last");
        // Always rank the whole family, including for exact-ID previews.
        if (!r.artifact_id.empty() && a["artifact_id"] != r.artifact_id) continue;
        if (reasons.empty()) {
            row["decision"] = "reclaim";
            reasons.append("outside_window");
            plan["eligible_ids"].append(a["artifact_id"]);
        } else row["decision"] = "keep";
        plan["entries"].append(row);
    }
    require(r.artifact_id.empty() || !plan["entries"].empty(), "not_found",
            "No such active artifact in this family.");
    plan["plan_hash"] = sha256_hex(encode(plan));
    return plan;
}

void apply_retention(Registry& db, const Request& r, Value& out, Json::Int64 now) {
    require(r.confirm && digest(r.plan_hash), "confirmation_required",
            "Review the exact retention plan and supply --plan-hash and --confirm.");
    const auto replay = db.scalar("SELECT count(*) FROM artifacts WHERE retired_by=? AND family=?",
                                  {r.plan_hash, r.family}) != 0;
    if (!replay) {
        const auto plan = plan_retention(db, r, now);
        require(plan["plan_hash"] == r.plan_hash, "stale_plan", "Family changed. Review a new plan.");
        for (const auto& id : plan["eligible_ids"]) {
            const auto a = db.exact(id.asString());
            require(a["storage"]["kind"] == "local_blob" && a["channel"] == "candidate",
                    "registry_error", "Only local candidates can be retired.");
            Value tombstone;
            tombstone["sha256"] = a["sha256"];
            tombstone["retired_at_unix"] = now;
            tombstone["agent"] = r.agent;
            tombstone["selection"] = r.artifact_id;
            tombstone["pending_blob"] = a["storage"]["blob_id"];
            tombstone["manifest_sha256"] = a["storage"]["manifest_sha256"];
            tombstone["byte_count"] = a["byte_count"];
            db.run("UPDATE artifacts SET record=?, retired_by=? WHERE id=? AND retired_by IS NULL",
                   {encode(tombstone), r.plan_hash, id.asString()});
        }
        if (!plan["eligible_ids"].empty()) db.advance(r.family);
        // Fence readers before unlinking. A terminated process leaves exact
        // pending tombstones, never a live record pointing at deleted bytes.
        db.commit();
        db.run("BEGIN IMMEDIATE");
    }

    out["plan_hash"] = r.plan_hash;
    out["replayed"] = replay;
    out["retired_ids"] = Value(Json::arrayValue);
    std::vector<std::pair<std::string, Value>> pending;
    {
        auto q = db.query("SELECT id,record,blob FROM artifacts WHERE retired_by=? AND family=? ORDER BY seq DESC",
                          {r.plan_hash, r.family});
        while (q.step()) {
            const auto row = parse_object(q.text(1), "registry_error");
            require(row["selection"] == r.artifact_id, "stale_plan", "Plan scope differs from the approved scope.");
            out["retired_ids"].append(q.text(0));
            if (!row["pending_blob"].isNull()) {
                require(row["pending_blob"] == q.text(2), "registry_error", "Retired blob identity mismatch.");
                pending.emplace_back(q.text(0), row);
            }
        }
    }
    for (auto& [id, row] : pending) {
        // Another version or a publisher between transactions may share the
        // content. Only the last live owner is allowed to release the pair.
        if (!db.scalar("SELECT count(*) FROM artifacts WHERE blob=? AND retired_by IS NULL",
                       {row["pending_blob"].asString()})) {
            try {
                reclaim_blob(r, row);
            } catch (const std::exception&) {
                throw Failure("cleanup_pending", "Retirement committed. Inspect controlled storage and replay the same approved plan.");
            }
        }
        for (const auto key : {"pending_blob", "manifest_sha256", "byte_count"}) row.removeMember(key);
        db.run("UPDATE artifacts SET record=? WHERE id=? AND retired_by=?", {encode(row), id, r.plan_hash});
    }
}

} // namespace

Value error(const std::string& operation, const std::string& code, const std::string& message) {
    Value out;
    out["schema"] = "kob.artifact.v1";
    out["operation"] = operation;
    out["ok"] = false;
    out["error"]["code"] = code;
    out["error"]["message"] = message;
    return out;
}

Value execute(const Request& r) {
    const auto& op = r.operation;
    try {
        require(token(r.product) && safe_filename(r.product) && !r.product_root.empty(),
                "invalid_argument", "Select one product explicitly.");
        check_path(r.product_root);
        check_path(r.product_root / "items");
        require(fs::is_directory(r.product_root / "items"), "product_not_found", "Product root is not initialized.");
        const bool publication = op == "publish" || op == "register";
        const bool retention = op == "retention.plan" || op == "retention.apply";
        const bool discovery = op == "list" || op == "search" || op == "resolve";
        const bool mutating = !discovery && op != "retention.plan" && op != "status" &&
                              op != "show" && op != "materialize";
        require(!mutating || token(r.agent), "invalid_argument", "A named agent is required for mutations.");
        require((!retention && op != "policy.set") || token(r.family),
                "invalid_argument", "A single family is required.");
        require(r.keep_last >= 0 && r.keep_last <= 1000 && (op != "policy.set" || r.keep_last > 0),
                "invalid_argument", "Keep-last must be between 1 and 1000.");
        require(r.artifact_id.empty() || (r.artifact_id.starts_with("art-") && digest(r.artifact_id.substr(4))),
                "invalid_argument", "Expected an exact artifact ID.");
        Registry db(r, publication || op == "policy.set");
        const auto now = now_seconds();
        Value out;
        out["schema"] = "kob.artifact.v1";
        out["operation"] = op;
        out["ok"] = true;
        if (discovery) {
            discover(db, r, out, now);
        } else if (publication) {
            out["artifact"] = describe(db, r, publish(db, r, now), now);
        } else if (op == "policy.set") {
            db.run("INSERT OR IGNORE INTO families(name) VALUES(?)", {r.family});
            db.run("UPDATE families SET keep_last=? WHERE name=?", {std::to_string(r.keep_last), r.family});
            db.advance(r.family);
            out["family"] = r.family;
            out["keep_last"] = r.keep_last;
        } else if (op == "retention.plan") {
            out["plan"] = plan_retention(db, r, now);
        } else if (op == "retention.apply") {
            apply_retention(db, r, out, now);
        } else {
            require(!r.artifact_id.empty(), "invalid_argument", "An exact artifact ID is required.");
            if (op == "status") {
                const auto retired = db.retirement(r.artifact_id);
                if (!retired.isNull()) {
                    out["retirement"] = retired;
                    db.commit();
                    return out;
                }
            }
            auto a = db.exact(r.artifact_id);
            check_expected(r, a);
            if (op == "materialize") out["receipt"] = materialize(r, a);
            else if (op != "show" && op != "status") update_protection(db, r, a, out, now);
            out["artifact"] = describe(db, r, a, now);
        }
        db.commit();
        return out;
    } catch (const Failure& e) {
        return error(op, e.code, e.what());
    } catch (const fs::filesystem_error&) {
        return error(op, "storage_error", "Controlled storage operation failed.");
    } catch (const std::exception&) {
        return error(op, "registry_error", "Artifact registry operation failed.");
    }
}

} // namespace kano::backlog_ops::artifact
