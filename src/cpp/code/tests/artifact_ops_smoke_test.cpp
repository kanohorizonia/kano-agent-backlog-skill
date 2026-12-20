#include "kano/backlog_core/validation/sha256.hpp"
#include "kano/backlog_ops/artifact/artifact_ops.hpp"

#include <json/json.h>
#include <kano_process.h>
#include <kano_unattended.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace kano::backlog_ops::artifact;
using kano::backlog_core::sha256_hex;
using Json::Value;

void expect(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

void write(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file << bytes;
    expect(file.good(), "fixture write failed " + path.filename().string());
}

std::string read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    expect(file.good(), "fixture file missing " + path.filename().string());
    return {std::istreambuf_iterator<char>(file), {}};
}

Value run(const Request& request, const std::string& code = {}) {
    const auto result = execute(request);
    expect(result["schema"] == "kob.artifact.v1" && result["operation"] == request.operation &&
           result["ok"].asBool() == code.empty() && (code.empty() || result["error"]["code"] == code),
           request.operation + " expected " + (code.empty() ? "success" : code) + ", got " + encode(result));
    return result;
}

struct Fixture {
    fs::path root;
    std::string product;
    fs::path dir;
    fs::path item;
    fs::path inbox;
    std::string family;

    Fixture(const fs::path& root, const std::string& product, std::string family)
        : root(root), product(product), dir(root / "products" / product),
          item(dir / "items/task/0000/TST-TSK-0001_owner.md"),
          inbox(dir / "artifacts/_incoming/draft.html"), family(std::move(family)) {
        write(item, "---\nid: TST-TSK-0001\nuid: 019c11e6-de87-7218-b89b-38c2e4e9cabd\n"
                    "type: Task\ntitle: Design owner\nstate: Proposed\npriority: P2\n"
                    "created: 2026-12-20\nupdated: 2026-12-20\n---\n\n# Worklog\n\n"
                    "2026-12-20 00:00 [agent=test] See [draft.html](draft.html) V1, now superseded.\n");
        write(inbox, "draft");
    }

    Request command(const std::string& operation, const std::string& id = {}) const {
        Request r;
        r.product_root = dir;
        r.product = product;
        r.operation = operation;
        r.agent = "fixture";
        r.family = family;
        r.artifact_id = id;
        return r;
    }

    Request publish(const std::string& version) const {
        auto r = command("publish");
        r.item_id = "TST-TSK-0001";
        r.kind = "html-prototype";
        r.media_type = "text/html";
        r.filename = "draft.html";
        r.version = version;
        return r;
    }

    Value draft(const std::string& version) const {
        write(inbox, "draft " + version);
        return run(publish(version))["artifact"];
    }

    fs::path blob(const Value& a) const {
        return dir / "artifacts/registry.local/blobs" / a["storage"]["blob_id"].asString();
    }

    Request apply(const std::string& id = {}) const {
        auto r = command("retention.apply", id);
        r.plan_hash = run(command("retention.plan", id))["plan"]["plan_hash"].asString();
        r.confirm = true;
        return r;
    }
};

std::string id(const Value& a) { return a["artifact_id"].asString(); }

void rolling(const fs::path& root) {
    Fixture f(root, "alpha", "gui");
    Fixture other(root, "beta", "gui");
    const auto original = read(f.item);
    auto accepted = f.command("resolve");
    accepted.channel = "accepted";
    run(accepted, "no_baseline");
    expect(!fs::exists(f.dir / "artifacts/registry.local"), "discovery created persistent state");

    std::vector<Value> drafts;
    for (int n = 1; n <= 105; ++n) {
        const auto a = f.draft("V" + std::to_string(n));
        expect(a["publication_sequence"].asInt() == n && a["pins"].empty() &&
               a["publication"]["git"] == "excluded" && a["publication"]["remote"] == "unknown",
               "wrong sequence, publication or implicit pin");
        drafts.push_back(a);
    }
    expect(read(f.item) == original, "publication changed the historical worklog");
    expect(run(f.command("resolve"))["artifact"]["version"] == "V105", "lexical version order used");
    run(accepted, "no_baseline");
    auto search = f.command("search");
    search.filename = "draft.html";
    search.kind = "html-prototype";
    search.item_id = "TST-TSK-0001";
    search.query = "PROTOTYPE Gui";
    search.version = "V10";
    auto rows = run(search)["artifacts"];
    expect(rows.size() == 1 && id(rows[0]) == id(drafts[9]), "exact semantic selection");
    search.item_id = drafts[9]["item_uid"].asString();
    expect(run(search)["artifacts"].size() == 1, "owner UID lookup");
    auto scoped = f.command("resolve", id(drafts[9]));
    scoped.family = "different";
    run(scoped, "not_found");
    auto list = f.command("list");
    list.limit = 2;
    const auto page = run(list);
    list.before_sequence = page["next_before_sequence"].asInt64();
    expect(run(list)["artifacts"][0]["version"] == "V103", "pagination lost publication order");
    const auto external = other.draft("V1");
    expect(id(external) != id(drafts[0]), "product missing from identity");
    run(other.command("show", id(drafts[0])), "not_found");
    auto other_family = f;
    other_family.family = "other";
    const auto untouched = other_family.draft("other-V1");
    auto ambiguous = f.command("resolve");
    ambiguous.family.clear();
    run(ambiguous, "ambiguous_artifact");

    const auto stale = f.apply();
    auto promote = f.command("promote", id(drafts[1]));
    run(promote);
    expect(id(run(accepted)["artifact"]) == id(drafts[1]), "explicit promotion did not resolve");
    run(stale, "stale_plan");
    auto pin = f.command("pin", id(drafts[2]));
    pin.reference = "review";
    run(pin);
    run(pin);
    auto reference = f.command("reference.add", id(drafts[3]));
    reference.reference = "TST-TSK-0002";
    run(reference);
    auto lease = f.command("lease.acquire", id(drafts[4]));
    lease.holder = "work-order";
    lease.ttl_seconds = 300;
    const auto before_lease = f.apply();
    const auto leased = run(lease)["lease"];
    run(before_lease, "stale_plan");
    auto plan = run(f.command("retention.plan"))["plan"];
    expect(plan["eligible_ids"].size() == 98 && plan["keep_last"].asInt() == 3, "rolling window count");
    std::set<std::string> reasons;
    for (const auto& row : plan["entries"])
        for (const auto& reason : row["reasons"]) reasons.insert(reason.asString());
    expect(reasons == std::set<std::string>{"accepted_baseline", "pinned", "durable_reference",
           "active_lease", "keep_last", "outside_window"}, "protection reasons incomplete");
    auto apply = f.apply();
    apply.confirm = false;
    run(apply, "confirmation_required");
    apply.confirm = true;
    auto wrong_scope = apply;
    wrong_scope.product = other.product;
    wrong_scope.product_root = other.dir;
    run(wrong_scope, "stale_plan");
    expect(fs::exists(f.blob(drafts[0]) / "payload.bin"), "preview reclaimed bytes");
    const auto result = run(apply);
    expect(result["retired_ids"] == plan["eligible_ids"], "approved set differs from actual retirements");
    expect(run(apply)["replayed"].asBool(), "replay not recognized");
    expect(!fs::exists(f.blob(drafts[0])) && read(f.item) == original, "historical mention pinned V1");
    run(f.command("show", id(drafts[0])), "artifact_retired");
    const auto audit = run(f.command("status", id(drafts[0])))["retirement"];
    expect(audit["plan_hash"] == apply.plan_hash && !audit["cleanup_pending"].asBool() &&
           audit["version"] == "V1", "compact retirement evidence unavailable");
    run(f.publish("V1"), "artifact_retired");
    expect(run(f.command("list"))["artifacts"].size() == 7, "retained set size");
    for (const auto n : {1, 2, 3, 4, 102, 103, 104})
        expect(fs::exists(f.blob(drafts[n]) / "payload.bin"), "protected payload missing");
    expect(fs::exists(f.blob(untouched)) && fs::exists(other.blob(external)), "scope isolation failed");

    pin.operation = "unpin";
    run(pin);
    reference.operation = "reference.remove";
    run(reference);
    auto release = f.command("lease.release", id(drafts[4]));
    release.lease_id = leased["lease_id"].asString();
    run(release);
    run(release, "lease_not_found");
    auto policy = f.command("policy.set");
    policy.keep_last = 2;
    run(policy);
    auto single = f.apply(id(drafts[2]));
    expect(run(single)["retired_ids"].size() == 1 && fs::exists(f.blob(drafts[3])),
           "exact selection must not reclaim a sibling");
    run(f.apply());
    const auto kept = run(f.command("list"))["artifacts"];
    expect(kept.size() == 3 && kept[0]["version"] == "V105" && kept[1]["version"] == "V104" &&
           kept[2]["version"] == "V2", "configured window plus baseline");
    f.draft("V106");
    expect(id(run(accepted)["artifact"]) == id(drafts[1]), "a draft displaced the baseline");
    run(f.command("promote", id(drafts[104])));
    run(f.command("promote", id(drafts[103])));
    expect(id(run(accepted)["artifact"]) == id(drafts[103]), "accepted resolution ignored promotion order");
}

void le16(std::string& data, unsigned n) {
    data.push_back(static_cast<char>(n));
    data.push_back(static_cast<char>(n >> 8));
}
void le32(std::string& data, unsigned n) {
    le16(data, n);
    le16(data, n >> 16);
}

// One independent ZIP32 fixture for "hello", stored or raw DEFLATE.
std::string zip(const std::string& name, bool deflate = true) {
    const std::string body = deflate ? std::string("\xcb\x48\xcd\xc9\xc9\x07\x00", 7) : "hello";
    std::string common;
    for (auto n : {20, 0, deflate ? 8 : 0, 0, 0}) le16(common, n);
    le32(common, 0x3610a686);
    le32(common, static_cast<unsigned>(body.size()));
    le32(common, 5);
    le16(common, static_cast<unsigned>(name.size()));
    le16(common, 0);
    std::string file = "PK\x03\x04" + common + name + body;
    std::string central = "PK\x01\x02\x14\x03" + common + std::string(14, '\0') + name;
    std::string result = file + central + "PK\x05\x06";
    for (auto n : {0, 0, 1, 1}) le16(result, n);
    le32(result, static_cast<unsigned>(central.size()));
    le32(result, static_cast<unsigned>(file.size()));
    le16(result, 0);
    return result;
}

void legacy(const fs::path& root) {
    Fixture f(root, "legacy", "design");
    auto r = f.publish("V15.6");
    r.operation = "register";
    r.blob_id = "blob-2e3fef98c846763f";
    r.entry = "Prototype.html";
    const auto folder = f.dir / "artifacts" / r.item_id / "blobs" / r.blob_id;
    const auto payload = folder / "payload.bin";
    const auto manifest = folder / "manifest.json";
    const auto bytes = zip(r.entry);
    const auto stage = [&](const std::string& content) {
        Value m;
        m["schema"] = "koa.artifact.blob.v1";
        m["product"] = r.product;
        m["item_id"] = r.item_id;
        m["artifact_id"] = m["blob_id"] = r.blob_id;
        m["content_type"] = "application/zip";
        m["payload_filename"] = "payload.bin";
        m["filename"] = "Prototype.zip";
        m["byte_count"] = Json::UInt64(content.size());
        m["sha256"] = sha256_hex(content);
        write(payload, content);
        write(manifest, encode(m));
        return m;
    };
    const auto m = stage(bytes);
    const auto a = run(r)["artifact"];
    expect(id(a) == id(run(r)["artifact"]), "registration must be idempotent");
    expect(a["materialized_sha256"] == "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824" &&
           a["sha256"] != a["materialized_sha256"], "wrong unpacked digest");
    expect(!fs::exists(f.dir / "artifacts/registry.local/blobs"), "legacy registration copied a payload");
    auto find = f.command("search");
    for (const auto& name : {"Prototype.zip", "Prototype.html"}) {
        find.filename = name;
        find.version = "V15.6";
        expect(id(run(find)["artifacts"][0]) == id(a), "source or member lookup failed");
    }
    auto restore = f.command("materialize", id(a));
    restore.workspace = root / "dest";
    fs::create_directory(restore.workspace);
    restore.expected_sha256 = a["sha256"].asString();
    restore.expected_materialized_sha256 = std::string(64, '0');
    run(restore, "stale_artifact");
    restore.expected_materialized_sha256 = a["materialized_sha256"].asString();
    write(payload, bytes.substr(1));
    run(restore, "size_mismatch");
    write(payload, std::string(bytes.size(), 'x'));
    run(restore, "digest_mismatch");
    run(f.command("promote", id(a)), "digest_mismatch");
    expect(run(find)["artifacts"].size() == 1, "search attempted content verification");
    fs::remove(payload);
    expect(run(f.command("status", id(a)))["artifact"]["publication"]["local"] == "missing",
           "missing local payload hidden");
    run(restore, "payload_missing");
    write(payload, bytes);
    for (auto key : {"product", "item_id", "blob_id", "payload_filename", "filename", "schema"}) {
        auto wrong = m;
        wrong[key] = "../rogue";
        write(manifest, encode(wrong));
        run(restore, "invalid_manifest");
    }
    write(manifest, encode(m));
    const auto target = restore.workspace / r.entry;
    expect(!fs::exists(target), "failed verification leaked output");
    auto traversal = restore;
    traversal.workspace = root / "dest" / ".." / "dest";
    run(traversal, "unsafe_path");
    traversal.workspace = f.dir / "items";
    run(traversal, "unsafe_path");
#ifndef _WIN32
    fs::create_directory_symlink(root / "dest", root / "link");
    traversal.workspace = root / "link";
    run(traversal, "unsafe_path");
    fs::create_symlink(root / "escaped", target);
    run(restore, "unsafe_path");
    expect(!fs::exists(root / "escaped"), "followed an output symlink");
    fs::remove(target);
#endif
    const auto receipt = run(restore)["receipt"];
    expect(receipt["artifact_id"] == id(a) && receipt["filename"] == r.entry &&
           receipt["relative_path"] == r.entry && receipt["outcome"] == "materialized" &&
           receipt["materialized_byte_count"].asInt() == 5 && read(target) == "hello", "named materialization");
    run(restore, "destination_exists");
    expect(read(target) == "hello", "destination overwritten");

    auto bad = r;
    bad.version = "bad";
    bad.entry = "../Prototype.html";
    run(bad, "invalid_argument");
    bad = r;
    bad.blob_id = "../rogue";
    run(bad, "invalid_argument");
    bad = r;
    bad.version = "bad";
    bad.entry = "other.html";
    run(bad, "invalid_archive");
    std::vector<std::string> invalid = {"PK", bytes.substr(0, bytes.size() - 1), zip("../bad.html"),
                                         zip("C:bad.html"), bytes + "trailing"};
    auto corrupted = bytes;
    corrupted[30 + r.entry.size()] ^= 1;
    invalid.push_back(corrupted);
    const auto central = bytes.find("PK\x01\x02");
    for (const auto offset : {std::size_t(6), std::size_t(14), std::size_t(22),
                              central + 8, central + 24, central + 46, bytes.size() - 12}) {
        auto changed = bytes;
        changed[offset] ^= 1;
        invalid.push_back(changed);
    }
    auto symlink = bytes;
    symlink[central + 41] = static_cast<char>(0xa1);
    invalid.push_back(symlink);
    auto oversized = bytes;
    oversized[25] = oversized[central + 27] = 0x7f;
    invalid.push_back(oversized);
    for (const auto& data : invalid) {
        stage(data); // Recompute outer SHA so the archive validator itself must reject it.
        run(r, "invalid_archive");
    }
    r.version = "stored";
    // Distinct legacy blob IDs model immutable, provider-owned pairs.
    r.blob_id = "stored-test";
    const auto stored = f.dir / "artifacts" / r.item_id / "blobs" / r.blob_id;
    const auto stored_bytes = zip(r.entry, false);
    auto stored_manifest = m;
    stored_manifest["artifact_id"] = stored_manifest["blob_id"] = r.blob_id;
    stored_manifest["byte_count"] = Json::UInt64(stored_bytes.size());
    stored_manifest["sha256"] = sha256_hex(stored_bytes);
    write(stored / "payload.bin", stored_bytes);
    write(stored / "manifest.json", encode(stored_manifest));
    expect(run(r)["artifact"]["materialized_sha256"] == a["materialized_sha256"], "stored ZIP");
    auto png = r;
    png.kind = "image";
    png.version = "png";
    png.entry.clear();
    png.blob_id = "book-png-0123456789abcdef";
    const auto png_dir = f.dir / "artifacts" / r.item_id / "blobs" / png.blob_id;
    const std::string png_bytes("\x89PNG\r\n\x1a\n\0", 9);
    auto image = m;
    image.removeMember("blob_id");
    image["schema"] = "koa.book_note.staged_png.v1";
    image["artifact_id"] = png.blob_id;
    image["content_type"] = "image/png";
    image["filename"] = "page.png";
    image["byte_count"] = Json::UInt64(png_bytes.size());
    image["sha256"] = sha256_hex(png_bytes);
    write(png_dir / "payload.bin", png_bytes);
    write(png_dir / "manifest.json", encode(image));
    auto export_png = f.command("materialize", id(run(png)["artifact"]));
    export_png.expected_sha256 = sha256_hex(png_bytes);
    export_png.workspace = restore.workspace;
    run(export_png);
    expect(read(restore.workspace / "page.png") == png_bytes, "staged PNG bytes or name changed");
    write(payload, bytes);
    write(manifest, encode(m));
    for (int i = 0; i < 5; ++i) f.draft("new" + std::to_string(i));
    run(f.apply());
    expect(read(payload) == bytes && read(manifest) == encode(m), "external controlled pair was touched");
}

void recovery(const fs::path& root) {
    Fixture f(root, "recovery", "shared");
    auto init = f.command("policy.set");
    init.keep_last = 1;
    run(init);
    const auto registry = f.dir / "artifacts/registry.local/registry.sqlite3";
    const auto fixture_sql = [&](const char* sql) {
        sqlite3* db = nullptr;
        expect(sqlite3_open_v2(registry.string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
               "open isolated registry");
        const auto rc = sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
        sqlite3_close(db);
        expect(rc == SQLITE_OK, "configure interrupted publication fixture");
    };
    // Abort the metadata write after the controlled pair is durable.
    fixture_sql("CREATE TRIGGER interrupt_publish BEFORE UPDATE OF record ON artifacts "
                "BEGIN SELECT RAISE(ABORT,'interrupted'); END");
    auto first = f.publish("v1");
    run(first, "registry_error");
    expect(run(f.command("list"))["artifacts"].empty(), "partial publication was discoverable");
    fixture_sql("DROP TRIGGER interrupt_publish");
    const auto a = run(first)["artifact"];
    expect(a["publication_sequence"].asInt() == 1 && fs::exists(f.blob(a) / "manifest.json"),
           "publish did not recover the uncommitted pair");
    auto second = f.publish("v2");
    const auto b = run(second)["artifact"];
    expect(f.blob(a) == f.blob(b), "identical owner content was duplicated");
    run(f.apply());
    expect(read(f.blob(b) / "payload.bin") == "draft", "cleanup deleted the shared live blob");
    const auto manifest = f.blob(b) / "manifest.json";
    const auto body = read(manifest);
    fs::remove(manifest);
    expect(id(run(second)["artifact"]) == id(b) && read(manifest) == body, "publish retry recovery");
    write(f.inbox, "different content");
    run(second, "version_conflict");
    const auto newer = f.draft("v3");
    auto approved = f.apply();
    // Simulate a failed unlink after the transactional retirement fence.
    write(manifest, "{}");
    run(approved, "cleanup_pending");
    expect(run(f.command("status", id(b)))["retirement"]["cleanup_pending"].asBool(),
           "interrupted cleanup not visible");
    run(f.command("show", id(b)), "artifact_retired");
    expect(fs::exists(f.blob(b) / "payload.bin"), "damaged pair was removed without verification");
    write(manifest, body);
    expect(run(approved)["replayed"].asBool() && !fs::exists(f.blob(b)), "approved replay did not finish");
    expect(fs::exists(f.blob(newer)), "retirement replay crossed into the live set");
    const auto old = f.apply();
    f.draft("v4");
    run(old, "stale_plan");
    auto lease = f.command("lease.acquire", id(newer));
    lease.holder = "test";
    lease.ttl_seconds = 1;
    run(lease);
    const auto during = f.apply();
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    run(during, "stale_plan");
    run(f.apply());
    expect(!fs::exists(f.blob(newer)), "expired lease prevented collection");
    auto input = f.publish("bad-name");
    input.filename = "../outside";
    run(input, "invalid_argument");
    input.filename = "CON.html";
    run(input, "invalid_argument");
    input.filename = "named-v5.html";
    input.inbox_name = "draft.html";
    const auto renamed = run(input)["artifact"];
    expect(renamed["filename"] == input.filename && !fs::exists(f.inbox.parent_path() / input.filename),
           "reusable inbox lost the original filename");
    input.inbox_name = "../draft.html";
    run(input, "invalid_argument");
    input.inbox_name.clear();
    fs::create_hard_link(f.inbox, f.dir / "artifacts/_incoming/link.html");
    input.filename = "link.html";
    run(input, "unsafe_path");
}

Value cli(const Fixture& f, const fs::path& binary, std::vector<std::string> args) {
    const auto executable = binary.string();
    args.insert(args.begin(), "artifact");
    args.insert(args.end(), {"--product", f.product, "--backlog-root", f.root.string(), "--format", "json"});
    std::vector<const char*> argv;
#ifdef _WIN32
    argv.push_back(executable.c_str());
#endif
    for (const auto& arg : args) argv.push_back(arg.c_str());
    KanoProcessOptions options{};
    options.executable = executable.c_str();
    options.argv = argv.data();
    options.argv_count = argv.size();
    options.mode = KANO_PROCESS_MODE_CAPTURE;
    options.timeout_ms = 30000;
    KanoProcessResult result{};
    expect(kano_process_run_ex(&options, &result), "CLI did not launch");
    const auto code = result.exit_code;
    const bool timeout = result.timed_out;
    const std::string text = result.stdout_data ? result.stdout_data : "";
    const std::string error = result.stderr_data ? result.stderr_data : "";
    kano_process_free_result(&result);
    std::istringstream input(text);
    Value doc;
    std::string errors;
    expect(!timeout && Json::parseFromStream(Json::CharReaderBuilder{}, input, &doc, &errors),
           "non-JSON CLI output " + text + " " + error);
    expect(doc["schema"] == "kob.artifact.v1" && doc["ok"].asBool() == (code == 0),
           "inconsistent CLI exit code " + text);
    return doc;
}

void race(const fs::path& root, const fs::path& binary) {
    Fixture f(root, "parallel", "gui");
    const auto old = f.draft("old");
    for (int i = 0; i < 4; ++i) f.draft("r" + std::to_string(i));
    const auto hash = f.apply().plan_hash;
    auto start = std::promise<void>();
    const auto ready = start.get_future().share();
    const auto launch = [&](std::vector<std::string> args) {
        return std::async(std::launch::async, [&, args] {
            ready.wait();
            return cli(f, binary, args);
        });
    };
    auto lease = launch({"lease", "acquire", "--agent", "fixture", "--artifact-id", id(old),
                         "--holder", "active", "--ttl-seconds", "300"});
    auto cleanup = launch({"retention", "apply", "--family", "gui", "--agent", "fixture",
                           "--plan-hash", hash, "--confirm"});
    auto resolve = launch({"resolve", "--family", "gui", "--channel", "candidate"});
    std::vector<std::future<Value>> writers;
    for (int n = 0; n < 6; ++n) {
        writers.push_back(launch({"publish", "--agent", "fixture", "--item-id", "TST-TSK-0001",
            "--family", "gui", "--kind", "html-prototype", "--artifact-version", "p" + std::to_string(n),
            "--filename", "draft.html", "--media-type", "text/html"}));
    }
    start.set_value();
    const auto protection = lease.get();
    const auto collected = cleanup.get();
    const auto resolved = resolve.get();
    expect(resolved["ok"].asBool() && resolved["artifact"]["publication_sequence"].asInt() >= 5,
           "no complete publication during contention");
    std::set<int> sequences;
    for (auto& writer : writers) {
        const auto reply = writer.get();
        expect(reply["ok"].asBool(), "concurrent publish " + encode(reply));
        sequences.insert(reply["artifact"]["publication_sequence"].asInt());
    }
    expect(sequences.size() == 6 && *sequences.rbegin() == 11, "concurrent publication sequence collision");
    expect(run(f.command("resolve"))["artifact"]["publication_sequence"].asInt() == 11, "concurrent latest");
    if (protection["ok"].asBool()) {
        expect(collected["error"]["code"] == "stale_plan" && fs::exists(f.blob(old)),
               "lease holder lost its payload");
        run(f.apply());
        expect(fs::exists(f.blob(old)), "new plan ignored an active lease");
        auto release = f.command("lease.release", id(old));
        release.lease_id = protection["lease"]["lease_id"].asString();
        run(release);
    } else {
        expect(protection["error"]["code"] == "artifact_retired" && collected["ok"].asBool(),
               "losing lease must observe a committed retirement");
    }
    run(f.apply());
    expect(run(f.command("list"))["artifacts"].size() == 3 && !fs::exists(f.blob(old)),
           "cleanup after contention did not converge");
    const auto current = run(f.command("resolve"))["artifact"];
    fs::create_directory(root / "output");
    const auto restore = cli(f, binary, {"materialize", "--workspace", (root / "output").string(),
        "--artifact-id", id(current), "--expected-sha256", current["sha256"].asString()});
    expect(restore["receipt"]["relative_path"] == "draft.html" &&
           read(root / "output/draft.html") == "draft r3", "CLI named restoration");
    const auto invalid = cli(f, binary, {"retention", "apply", "--family", "gui", "--agent", "test"});
    expect(invalid["error"]["code"] == "confirmation_required", "unguarded CLI retention");
    expect(cli(f, binary, {"list", "--unknown"})["error"]["code"] == "invalid_argument", "CLI usage error");
}

} // namespace

int main(int argc, char** argv) {
    kano::infra::ConfigureUnattendedExecution();
    fs::path root;
    try {
        expect(argc == 2, "provide the native CLI");
        const auto base = fs::canonical(fs::temp_directory_path());
        const auto candidate = base / ("ka" + std::to_string(std::random_device{}()));
        expect(fs::create_directory(candidate), "isolated fixture already exists");
        root = candidate;
        rolling(root);
        legacy(root);
        recovery(root);
        race(root, fs::absolute(argv[1]));
        fs::remove_all(root);
        std::cout << "artifact_ops_smoke_test: PASS (105 drafts, legacy ZIP, recovery, concurrent CLI)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "artifact_ops_smoke_test: FAIL: " << e.what() << '\n';
        if (!root.empty()) {
            std::error_code ignored;
            fs::remove_all(root, ignored);
        }
        return 1;
    }
}
