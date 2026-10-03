#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <map>
#include <kano_process.h>

#include "kano/backlog_core/frontmatter/canonical_store.hpp"
#include "kano/backlog_core/models/models.hpp"
#include <kano_unattended.hpp>
#include "kano/backlog_core/refs/ref_resolver.hpp"
#include "kano/backlog_core/validation/validator.hpp"
#include "kano/backlog_ops/index/backlog_index.hpp"
#include "kano/backlog_ops/workitem/workitem_ops.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace {

void expect(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::filesystem::path make_temp_root() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<unsigned int> dist(0, 0xffffff);
    std::ostringstream suffix;
    suffix << std::hex << dist(gen);

    std::filesystem::path root = std::filesystem::temp_directory_path() /
        "kano-backlog-workitem-smoke" /
        suffix.str();
    std::filesystem::create_directories(root / "items");
    std::filesystem::create_directories(root / "views");
    std::filesystem::create_directories(root / "_meta");
    return root;
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        throw std::runtime_error("failed to read " + path.string());
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

void write_text(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    if (!output.is_open()) {
        throw std::runtime_error("failed to write " + path.string());
    }
    output << text;
}

void set_ready_fields(kano::backlog_core::BacklogItem& item) {
    item.context = "Need deterministic parent sync coverage.";
    item.goal = "Update a child item without trusting stale indexed host paths.";
    item.approach = "Use isolated temp roots and a deliberately stale parent index row.";
    item.acceptance_criteria = "Child state update syncs the real parent file.";
    item.risks = "Low risk - isolated smoke fixture.";
}

bool diagnostics_contain(
    const kano::backlog_core::UpdateStateResult& result,
    const std::string& needle
) {
    for (const auto& diagnostic : result.intent_diagnostics) {
        if (diagnostic.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void expect_diagnostic_contains(
    const kano::backlog_core::UpdateStateResult& result,
    const std::string& needle,
    const std::string& message
) {
    expect(diagnostics_contain(result, needle), message);
}

void expect_no_diagnostic_contains(
    const kano::backlog_core::UpdateStateResult& result,
    const std::string& needle,
    const std::string& message
) {
    expect(!diagnostics_contain(result, needle), message);
}

bool admission_has_child_recommendation(
    const kano::backlog_ops::WorkOrderAdmissionResult& result,
    const std::string& child_id,
    const std::string& recommendation
) {
    for (const auto& child : result.candidate_children) {
        if (child.id == child_id && child.recommendation == recommendation) {
            return true;
        }
    }
    return false;
}

template <typename Fn>
void expect_throws_contains(Fn&& fn, const std::string& needle, const std::string& message) {
    try {
        fn();
    } catch (const std::exception& ex) {
        if (std::string(ex.what()).find(needle) != std::string::npos) return;
        throw std::runtime_error(message + " (unexpected diagnostic: " + ex.what() + ")");
    }
    throw std::runtime_error(message + " (operation unexpectedly succeeded)");
}

kano::backlog_ops::DuplicateAdmissionEvidence duplicate_admission(
    std::string query,
    std::vector<std::string> candidates = {},
    std::vector<std::string> read = {},
    bool override_requested = false,
    std::string rationale = ""
) {
    return {std::move(query), "test-product", std::move(candidates), std::move(read), "create", std::move(rationale), override_requested};
}

kano::backlog_core::CreateItemResult create_item_with_admission(
    kano::backlog_ops::BacklogIndex& index,
    const std::filesystem::path& root,
    const std::string& prefix,
    kano::backlog_core::ItemType type,
    const std::string& title,
    const std::string& agent,
    std::optional<std::string> parent = std::nullopt,
    std::string priority = "P2",
    std::vector<std::string> tags = {},
    std::string area = "general",
    std::string iteration = "backlog",
    std::optional<std::string> owner = std::nullopt,
    std::optional<std::string> reviewer = std::nullopt,
    std::string owner_source = "",
    std::string reviewer_source = ""
) {
    return kano::backlog_ops::WorkitemOps::create_item(
        index,
        root,
        prefix,
        type,
        title,
        agent,
        std::move(parent),
        std::move(priority),
        std::move(tags),
        std::move(area),
        std::move(iteration),
        std::move(owner),
        std::move(reviewer),
        std::move(owner_source),
        std::move(reviewer_source),
        duplicate_admission(title)
    );
}

std::string fixture_git(const std::filesystem::path& cwd, std::vector<std::string> args) {
    args.insert(args.begin(), {"-c", "user.name=Identity Fixture", "-c", "user.email=fixture@example.invalid",
        "-c", "commit.gpgsign=false", "-c", "core.hooksPath=" + (cwd / "fixture-no-hooks").string()});
    std::vector<const char*> argv;
    for (const auto& arg : args) argv.push_back(arg.c_str());
    const auto directory = cwd.string();
    KanoUnattendedProcessOptions options{};
    options.executable = "git";
    options.working_dir = directory.c_str();
    options.argv = argv.data();
    options.argv_count = argv.size();
    options.mode = KANO_PROCESS_MODE_CAPTURE;
    options.timeout_ms = 15000;
    options.cleanup_timeout_ms = 1000;
    options.capture_limits = {1024 * 1024, 64 * 1024};
    KanoUnattendedProcessResult result{};
    const bool completed = kano_process_run_unattended(&options, &result);
    const auto code = result.process.exit_code;
    const std::string output(result.process.stdout_data ? result.process.stdout_data : "", result.process.stdout_size);
    const std::string error(result.process.stderr_data ? result.process.stderr_data : "", result.process.stderr_size);
    kano_process_free_unattended_result(&result);
    expect(completed && code == 0, "disposable fixture Git command failed: " + error);
    return output;
}

std::map<std::string, std::string> fixture_snapshot(const std::filesystem::path& root) {
    std::map<std::string, std::string> result;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            result[entry.path().lexically_relative(root).generic_string()] = read_text(entry.path());
        }
    }
    return result;
}

void test_independent_clone_identity_admission() {
    using kano::backlog_core::CanonicalStore;
    using kano::backlog_core::ItemType;
    using kano::backlog_ops::BacklogIndex;
    using kano::backlog_ops::IncomingIdentityOptions;
    using kano::backlog_ops::WorkitemOps;
    const auto fixture = make_temp_root();
    const auto seed = fixture / "seed";
    const auto current = fixture / "current clone";
    const auto incoming = fixture / "incoming clone";
    const auto product_relative = std::filesystem::path("products") / "fixture-product";
    std::filesystem::create_directories(seed / product_relative / "items");
    fixture_git(seed, {"init", "--initial-branch=main"});
    write_text(seed / ".gitignore", ".cache/\n*.db\n*.db-wal\n*.db-shm\n");
    write_text(seed / product_relative / "items" / ".gitkeep", "");
    write_text(seed / "docs" / "not-an-item.md", "unrelated markdown without identity\n");
    fixture_git(seed, {"add", "--", ".gitignore", "products", "docs"});
    fixture_git(seed, {"commit", "-m", "Fixture base"});
    fixture_git(fixture, {"clone", "--no-hardlinks", seed.string(), current.string()});
    fixture_git(fixture, {"clone", "--no-hardlinks", seed.string(), incoming.string()});
    expect(std::filesystem::is_directory(current / ".git") && std::filesystem::is_directory(incoming / ".git"),
        "independent clones must have distinct Git common directories");

    kano::backlog_core::CreateItemResult current_item, incoming_item;
    {
        BacklogIndex current_index(current / product_relative / ".cache" / "index" / "backlog.db");
        BacklogIndex incoming_index(incoming / product_relative / ".cache" / "index" / "backlog.db");
        current_item = create_item_with_admission(current_index, current / product_relative,
            "CLN", ItemType::Bug, "Canonical local identity", "fixture");
        incoming_item = create_item_with_admission(incoming_index, incoming / product_relative,
            "CLN", ItemType::Bug, "Incoming independent identity", "fixture");
    }
    expect(current_item.id == incoming_item.id && current_item.uid != incoming_item.uid,
        "independent common-dir reservations must reproduce one display ID with two UIDs");
    write_text(current / product_relative / "items" / "ignored.index.md", "derived index\n");
    write_text(current / "ambiguous-reference.md", current_item.id + "\n");
    fixture_git(incoming, {"add", "--", "products"});
    fixture_git(incoming, {"commit", "-m", "Independent incoming identity"});
    fixture_git(current, {"fetch", incoming.string(), "main:refs/remotes/fixture/incoming"});
    IncomingIdentityOptions options;
    options.backlog_root = current;
    options.incoming_ref = "refs/remotes/fixture/incoming";
    const auto before = fixture_snapshot(fixture);
    const auto report = WorkitemOps::inspect_incoming_identities(options);
    expect(!report.admitted() && report.collisions.size() == 1, "two-clone display ID collision must reject");
    expect(report.current_items == 1 && report.incoming_items == 1, "ignore docs and .index.md; include local uncommitted item");
    const auto json = report.to_json();
    expect(json.find(current_item.uid) != std::string::npos && json.find(incoming_item.uid) != std::string::npos &&
        json.find(current_item.path.lexically_relative(current).generic_string()) != std::string::npos &&
        json.find(incoming_item.path.lexically_relative(incoming).generic_string()) != std::string::npos &&
        json.find("fixture-product") != std::string::npos,
        "collision must include both paths, UIDs and product");
    expect(json.find("Human review required") != std::string::npos && json.find("ambiguous backlinks") != std::string::npos,
        "repair remains explicitly human-controlled and UID-selected");
    expect(fixture_snapshot(fixture) == before,
        "inspection must preserve both clones, all item/backlink bytes, Git refs/index/config, sequences and reservations");
    const auto mutable_ref_report = report.incoming_tree;
    options.incoming_ref = mutable_ref_report;
    expect(!WorkitemOps::inspect_incoming_identities(options).admitted(), "explicit immutable tree OID must also reject");
    options.incoming_ref = "";
    expect_throws_contains([&] { (void)WorkitemOps::inspect_incoming_identities(options); },
        "incoming_ref_required", "missing ref must fail clearly");
    options.incoming_ref = "refs/remotes/fixture/missing";
    expect_throws_contains([&] { (void)WorkitemOps::inspect_incoming_identities(options); },
        "invalid_incoming_ref", "invalid ref must fail clearly");
    options.incoming_ref = "--all";
    expect_throws_contains([&] { (void)WorkitemOps::inspect_incoming_identities(options); },
        "invalid_ref_or_scan_limits", "option-like ref must fail closed");
    options.incoming_ref = report.incoming_tree;
    options.max_item_bytes = 8;
    expect_throws_contains([&] { (void)WorkitemOps::inspect_incoming_identities(options); },
        "item_byte_limit_exceeded", "byte cap must fail closed");
    options.max_item_bytes = 1024 * 1024;
    expect(fixture_snapshot(fixture) == before, "failed and repeated inspections must also be read-only");

    const auto current_bytes = read_text(current_item.path);
    for (const auto& key : {std::string("id"), std::string("uid")}) {
        const auto value = key == "id" ? current_item.id : current_item.uid;
        auto padded = current_bytes;
        const auto field = key + ": " + value;
        const auto position = padded.find(field);
        expect(position != std::string::npos, "fixture identity field must be present");
        padded.replace(position, field.size(), key + ": ' " + value + " '");
        write_text(current_item.path, padded);
        const auto invalid_before = fixture_snapshot(fixture);
        expect_throws_contains([&] { (void)WorkitemOps::inspect_incoming_identities(options); },
            "invalid_item_identity", "padded identity must fail closed rather than evade/create a collision");
        expect(fixture_snapshot(fixture) == invalid_before, "invalid identity inspection must remain read-only");
        write_text(current_item.path, current_bytes);
    }

    // Replace refs must not substitute an incoming blob's immutable identity.
    const auto incoming_path = incoming_item.path.lexically_relative(incoming).generic_string();
    auto blob_oid = fixture_git(current, {"rev-parse", report.incoming_tree + ":" + incoming_path});
    auto replacement_oid = fixture_git(current, {"hash-object", "-w", current_item.path.string()});
    blob_oid.erase(blob_oid.find_last_not_of("\r\n") + 1);
    replacement_oid.erase(replacement_oid.find_last_not_of("\r\n") + 1);
    fixture_git(current, {"replace", blob_oid, replacement_oid});
    const auto replaced_before = fixture_snapshot(fixture);
    expect(!WorkitemOps::inspect_incoming_identities(options).admitted(),
        "Git replace refs must never substitute a collision peer's UID");
    expect(fixture_snapshot(fixture) == replaced_before, "replace-ref inspection must remain read-only");

    CanonicalStore incoming_store(incoming / product_relative);
    auto drift = incoming_store.read(incoming_item.path);
    drift.uid = current_item.uid;
    drift.context = "Changed body is ordinary content drift of the same immutable identity.";
    incoming_store.write(drift);
    fixture_git(incoming, {"add", "--", "products"});
    fixture_git(incoming, {"commit", "-m", "Same UID content and path drift"});
    fixture_git(current, {"fetch", incoming.string(), "main:refs/remotes/fixture/same-uid"});
    options.incoming_ref = "refs/remotes/fixture/same-uid";
    const auto drift_before = fixture_snapshot(fixture);
    const auto drift_report = WorkitemOps::inspect_incoming_identities(options);
    expect(drift_report.admitted() && drift_report.same_uid_pairs == 1 && drift_report.collisions.empty(),
        "same UID on both sides with different body/path is ordinary drift, not a collision");
    expect(fixture_snapshot(fixture) == drift_before, "same-UID inspection must remain read-only");
    const auto shared_root = options.backlog_root;
    options.backlog_root = current / product_relative;
    options.single_product = "fixture-product";
    const auto nested_report = WorkitemOps::inspect_incoming_identities(options);
    expect(nested_report.admitted() && nested_report.current_items == 1 && nested_report.incoming_items == 1 &&
        nested_report.same_uid_pairs == 1,
        "nested canonical root must scope Git pathspec correctly and retain single-product identity");
    expect(fixture_snapshot(fixture) == drift_before, "nested-root inspection must remain read-only");
    options.backlog_root = shared_root;

    // Cross-product IDs share the display namespace; a new incoming product
    // absent from the canonical working tree must still participate.
    auto cross_product = drift;
    cross_product.uid = CanonicalStore::generate_uuid_v7();
    cross_product.file_path = incoming / "products" / "another-product" / "items" / "bug" / "0000" /
        (cross_product.id + "_another-product.md");
    CanonicalStore another_store(incoming / "products" / "another-product");
    another_store.write(cross_product);
    fixture_git(incoming, {"add", "--", "products"});
    fixture_git(incoming, {"commit", "-m", "Cross-product incoming collision"});
    fixture_git(current, {"fetch", incoming.string(), "main:refs/remotes/fixture/cross-product"});
    options.incoming_ref = "refs/remotes/fixture/cross-product";
    const auto cross_before = fixture_snapshot(fixture);
    const auto cross_report = WorkitemOps::inspect_incoming_identities(options);
    expect(!cross_report.admitted() && cross_report.to_json().find("another-product") != std::string::npos,
        "incoming-only product must not hide a display ID collision");
    expect(fixture_snapshot(fixture) == cross_before, "cross-product inspection must remain read-only");
    options.max_items = 1;
    expect_throws_contains([&] { (void)WorkitemOps::inspect_incoming_identities(options); },
        "incoming_item_limit_exceeded", "incoming item limit must fail closed");
    options.max_items = 16384;
    options.max_tree_entries = 1;
    expect_throws_contains([&] { (void)WorkitemOps::inspect_incoming_identities(options); },
        "entry_limit_exceeded", "entry scan limit must fail closed");
    expect(fixture_snapshot(fixture) == cross_before, "scan-limit failures must remain read-only");
    std::filesystem::remove_all(fixture);
}

} // namespace

int main(int argc, char** argv) {
    kano::infra::ConfigureUnattendedExecution();

    using kano::backlog_core::ItemState;
    using kano::backlog_core::ItemType;
    using kano::backlog_core::CanonicalStore;
    using kano::backlog_core::RefResolver;
    using kano::backlog_ops::BacklogIndex;
    using kano::backlog_ops::WorkitemOps;

    std::filesystem::path root;
    std::filesystem::path external_root;

    try {
        if (argc == 2 && std::string_view(argv[1]) == "--incoming-identities") {
            test_independent_clone_identity_admission();
            std::cout << "incoming_identity_smoke_test: PASS\n";
            return 0;
        }
        if (argc != 1) throw std::runtime_error("unknown WorkitemOps smoke test mode");
        root = make_temp_root();
        {
            BacklogIndex index(root / ".cache" / "index" / "backlog.db");
            index.initialize();

            // Simulate process termination after the durable request/ID reserve
            // but before the canonical item write. The retry must reuse that ID.
            const std::string crash_title = "Crash retry smoke";
            std::string crash_payload;
            for (const auto& field : {"CRH", "TSK", crash_title.c_str(), "opencode", "", "P2",
                     "general", "backlog", "", "", "", "", crash_title.c_str(),
                     "test-product", "create", "", "false", "0", "0", "0"}) {
                const std::string value = field;
                crash_payload += std::to_string(value.size()) + ":" + value;
            }
            const auto crash_reservation = index.reserve_next_number_for_request(
                "CRH", "TSK", "opencode", "crash-key", crash_payload);
            expect(!crash_reservation.existing_request, "crash fixture must reserve a new request");
            expect_throws_contains([&] {
                (void)index.reserve_next_number_for_request(
                    "CRH", "EPIC", "opencode", "crash-key", crash_payload);
            }, "reserved_id_request_payload_conflict",
                "a changed item type must not bypass a crash-era request key");
            expect_throws_contains([&] {
                (void)index.reserve_next_number_for_request(
                    "OTHER", "TSK", "opencode", "crash-key", crash_payload);
            }, "reserved_id_request_payload_conflict",
                "a changed prefix must not bypass a crash-era request key");
            const auto crash_created = WorkitemOps::create_item(
                index, root, "CRH", ItemType::Task, crash_title, "opencode",
                std::nullopt, "P2", {}, "general", "backlog", std::nullopt,
                std::nullopt, "", "", duplicate_admission(crash_title), "crash-key");
            std::ostringstream crash_expected_id;
            crash_expected_id << "CRH-TSK-" << std::setw(4) << std::setfill('0')
                              << crash_reservation.number;
            expect(crash_created.id == crash_expected_id.str(),
                "crash retry must reuse the durable reserved ID");
            const auto crash_receipt = root / "_meta" / "duplicate-admission" /
                (crash_created.id + ".json");
            const auto receipt_before_replay = read_text(crash_receipt);
            const auto crash_replayed = WorkitemOps::create_item(
                index, root, "CRH", ItemType::Task, crash_title, "opencode",
                std::nullopt, "P2", {}, "general", "backlog", std::nullopt,
                std::nullopt, "", "", duplicate_admission(crash_title), "crash-key");
            expect(crash_replayed.id == crash_created.id &&
                crash_replayed.uid == crash_created.uid && crash_replayed.idempotent_replay,
                "same-key replay must return the same canonical UID");
            expect(read_text(crash_receipt) == receipt_before_replay,
                "same-key replay must preserve the original admission receipt bytes");
            expect(std::filesystem::remove(crash_receipt),
                "crash fixture must remove only its own receipt");
            const auto receipt_recovered = WorkitemOps::create_item(
                index, root, "CRH", ItemType::Task, crash_title, "opencode",
                std::nullopt, "P2", {}, "general", "backlog", std::nullopt,
                std::nullopt, "", "", duplicate_admission(crash_title), "crash-key");
            expect(receipt_recovered.uid == crash_created.uid &&
                std::filesystem::exists(crash_receipt),
                "retry must restore a missing receipt without allocating another UID");
            expect_throws_contains([&] {
                (void)WorkitemOps::create_item(index, root, "CRH", ItemType::Task,
                    "Different request", "opencode", std::nullopt, "P2", {},
                    "general", "backlog", std::nullopt, std::nullopt, "", "",
                    duplicate_admission("Different request"), "crash-key");
            }, "idempotency_conflict", "same key with changed request must fail closed");

            auto first_evidence = duplicate_admission("a; scope=b");
            first_evidence.search_scope = "c";
            auto ambiguous_created = WorkitemOps::create_item(
                index, root, "AMB", ItemType::Task, "Evidence tuple smoke", "opencode",
                std::nullopt, "P2", {}, "general", "backlog", std::nullopt,
                std::nullopt, "", "", first_evidence, "ambiguous-key");
            auto second_evidence = duplicate_admission("a");
            second_evidence.search_scope = "b; scope=c";
            expect_throws_contains([&] {
                (void)WorkitemOps::create_item(
                    index, root, "AMB", ItemType::Task, "Evidence tuple smoke", "opencode",
                    std::nullopt, "P2", {}, "general", "backlog", std::nullopt,
                    std::nullopt, "", "", second_evidence, "ambiguous-key");
            }, "idempotency_conflict",
                "distinct evidence tuples with identical display worklogs must not replay");
            expect(CanonicalStore(root).read(ambiguous_created.path).uid == ambiguous_created.uid,
                "ambiguous evidence rejection must preserve the first canonical UID");

            const auto request_lock_path = root / ".cache" / "id-create.lock";
#ifdef _WIN32
            HANDLE held_request_lock = CreateFileW(request_lock_path.c_str(),
                GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            expect(held_request_lock != INVALID_HANDLE_VALUE,
                "active-writer fixture must acquire the KOB request lock");
#else
            const int held_request_lock = ::open(request_lock_path.c_str(),
                O_CREAT | O_RDWR, 0600);
            expect(held_request_lock >= 0 &&
                ::flock(held_request_lock, LOCK_EX) == 0,
                "active-writer fixture must acquire the KOB request lock");
#endif
            try {
                expect_throws_contains([&] {
                    (void)WorkitemOps::create_item(index, root, "LCK", ItemType::Task,
                        "Active writer smoke", "opencode", std::nullopt, "P2",
                        {}, "general", "backlog", std::nullopt, std::nullopt,
                        "", "", duplicate_admission("Active writer smoke"),
                        "active-writer-key");
                }, "active_writer_timeout",
                    "an active KOB writer must fail closed before allocation");
            } catch (...) {
#ifdef _WIN32
                CloseHandle(held_request_lock);
#else
                ::flock(held_request_lock, LOCK_UN);
                ::close(held_request_lock);
#endif
                throw;
            }
#ifdef _WIN32
            CloseHandle(held_request_lock);
#else
            ::flock(held_request_lock, LOCK_UN);
            ::close(held_request_lock);
#endif
            const auto after_writer = WorkitemOps::create_item(
                index, root, "LCK", ItemType::Task, "Active writer smoke", "opencode",
                std::nullopt, "P2", {}, "general", "backlog", std::nullopt,
                std::nullopt, "", "", duplicate_admission("Active writer smoke"),
                "active-writer-key");
            expect(after_writer.id == "LCK-TSK-0001",
                "active-writer failure must not advance the ID sequence");

            const auto missing_committed_root = root / "missing-committed-fixture";
            std::filesystem::create_directories(missing_committed_root / "items");
            std::filesystem::create_directories(missing_committed_root / "_meta");
            BacklogIndex missing_committed_index(
                missing_committed_root / ".cache" / "index" / "backlog.db");
            missing_committed_index.initialize();
            const auto missing_committed_item = WorkitemOps::create_item(
                missing_committed_index, missing_committed_root, "MIS", ItemType::Task,
                "Committed item relocation smoke", "opencode", std::nullopt,
                "P2", {}, "general", "backlog", std::nullopt, std::nullopt,
                "", "", duplicate_admission("Committed item relocation smoke"),
                "committed-missing-key");
            const auto preserved_item = missing_committed_root / "preserved" /
                missing_committed_item.path.filename();
            std::filesystem::create_directories(preserved_item.parent_path());
            std::filesystem::rename(missing_committed_item.path, preserved_item);
            expect_throws_contains([&] {
                (void)WorkitemOps::create_item(
                    missing_committed_index, missing_committed_root, "MIS", ItemType::Task,
                    "Committed item relocation smoke", "opencode", std::nullopt,
                    "P2", {}, "general", "backlog", std::nullopt, std::nullopt,
                    "", "", duplicate_admission("Committed item relocation smoke"),
                    "committed-missing-key");
            }, "request_committed_item_missing",
                "committed missing canonical item must not mint a replacement UID");
            expect(read_text(preserved_item).find(missing_committed_item.uid) !=
                std::string::npos,
                "committed missing-item failure must preserve recoverable original bytes");

            // A marker imported from an independent clone is not the durable
            // reservation authority, even if its request payload matches.
            const auto marker_root = root / "marker-authority-fixture";
            std::filesystem::create_directories(marker_root / "items");
            std::filesystem::create_directories(marker_root / "_meta");
            BacklogIndex marker_index(marker_root / ".cache" / "index" / "backlog.db");
            marker_index.initialize();
            CanonicalStore marker_store(marker_root);
            const auto reserved_marker = WorkitemOps::create_item(
                marker_index, marker_root, "AUT", ItemType::Task,
                "Marker authority smoke", "opencode", std::nullopt,
                "P2", {}, "general", "backlog", std::nullopt, std::nullopt,
                "", "", duplicate_admission("Marker authority smoke"),
                "marker-authority-key");
            const auto original_marker = marker_store.read(reserved_marker.path);
            const auto preserved_marker = marker_root / "preserved" /
                reserved_marker.path.filename();
            std::filesystem::create_directories(preserved_marker.parent_path());
            std::filesystem::rename(reserved_marker.path, preserved_marker);
            auto foreign_marker = marker_store.create(
                "AUT", ItemType::Task, "Marker authority smoke", 777);
            foreign_marker.external = original_marker.external;
            marker_store.write(foreign_marker);
            expect_throws_contains([&] {
                (void)WorkitemOps::create_item(
                    marker_index, marker_root, "AUT", ItemType::Task,
                    "Marker authority smoke", "opencode", std::nullopt,
                    "P2", {}, "general", "backlog", std::nullopt,
                    std::nullopt, "", "",
                    duplicate_admission("Marker authority smoke"),
                    "marker-authority-key");
            }, "reservation_identity_conflict",
                "matching imported marker must not override the reserved ID");
            expect(std::filesystem::remove(*foreign_marker.file_path),
                "marker fixture must remove only its own imported item");
            foreign_marker = original_marker;
            foreign_marker.uid = marker_store.create(
                "AUT", ItemType::Task, "Foreign UID", 778).uid;
            marker_store.write(foreign_marker);
            expect(std::filesystem::remove(
                marker_root / "_meta" / "duplicate-admission" /
                    (reserved_marker.id + ".json")),
                "marker fixture must remove only its own receipt");
            expect_throws_contains([&] {
                (void)WorkitemOps::create_item(
                    marker_index, marker_root, "AUT", ItemType::Task,
                    "Marker authority smoke", "opencode", std::nullopt,
                    "P2", {}, "general", "backlog", std::nullopt,
                    std::nullopt, "", "",
                    duplicate_admission("Marker authority smoke"),
                    "marker-authority-key");
            }, "reservation_identity_conflict",
                "matching imported marker must not override the reserved UID");
            expect(read_text(preserved_marker).find(reserved_marker.uid) !=
                std::string::npos,
                "foreign marker failure must preserve the original UID bytes");

            auto created = create_item_with_admission(index, root, "TST", ItemType::Task, "Native workitem smoke", "opencode");
            expect(created.id.rfind("TST-TSK-", 0) == 0, "created id should use task prefix");

            auto loaded_path = index.get_path_by_id(created.id);
            expect(loaded_path.has_value(), "created item should be indexed");
            const auto created_text = read_text(created.path);
            expect(created_text.find("# Non-Goals / Do Not") != std::string::npos, "created item template should include Non-Goals / Do Not");
            expect(created_text.find("# Intent Amendments") != std::string::npos, "created item template should include Intent Amendments");
            expect(created_text.find("work_intent: implementation") != std::string::npos, "created item template should include default work_intent");
            expect(created_text.find("execution_mode: null") != std::string::npos, "created item template should include execution_mode placeholder");
            expect(created_text.find("result_contract: null") != std::string::npos, "created item template should include result_contract placeholder");
            expect(created_text.find("evidence_requirement: null") != std::string::npos, "created item template should include evidence_requirement placeholder");
            expect(created_text.find("follow_up_policy: null") != std::string::npos, "created item template should include follow_up_policy placeholder");
            expect(created_text.find("no_go_or_defer_policy: null") != std::string::npos, "created item template should include no_go_or_defer_policy placeholder");
            expect(created_text.find("intent.author: null") != std::string::npos, "created item template should include intent.author placeholder");
            expect(created_text.find("intent.source: null") != std::string::npos, "created item template should include intent.source placeholder");
            expect(created_text.find("intent.owner: null") != std::string::npos, "created item template should include intent.owner placeholder");
            expect(created_text.find("intent.rationale: null") != std::string::npos, "created item template should include intent.rationale placeholder");
            expect(created_text.find("intent.reviewers: []") != std::string::npos, "created item template should include intent.reviewers placeholder");
            expect(created_text.find("intent.provenance_refs: []") != std::string::npos, "created item template should include intent.provenance_refs placeholder");
            expect(created_text.find("intent.conflicts_with: []") != std::string::npos, "created item template should include intent.conflicts_with placeholder");
            expect(created_text.find("intent.supersedes: []") != std::string::npos, "created item template should include intent.supersedes placeholder");

            auto queried = index.query_items(ItemType::Task, std::nullopt);
            expect(!queried.empty(), "task item should appear in index query");

            CanonicalStore store(root);

            const auto title_root = make_temp_root();
            {
                BacklogIndex title_index(title_root / ".cache" / "index" / "backlog.db");
                title_index.initialize();
                CanonicalStore title_store(title_root);

                const auto title_parent = create_item_with_admission(
                    title_index,
                    title_root,
                    "TTL",
                    ItemType::Initiative,
                    "Title round-trip parent",
                    "opencode");
                const std::vector<std::pair<std::string, std::optional<std::string>>> title_cases = {
                    {"Plain compact create title", std::nullopt},
                    {"Punctuation: compact/full - title", std::nullopt},
                    {std::string("Unicode ") + "\xE6\xA8\x99\xE9\xA1\x8C", std::nullopt},
                    {"Embedded \"quoted\" title", std::nullopt},
                    {"\"Intentional boundary quotes\"", std::nullopt},
                    {"Parented Epic title", title_parent.id},
                };

                for (const auto& [expected_title, parent] : title_cases) {
                    const auto type = parent ? ItemType::Epic : ItemType::Task;
                    const auto title_created = create_item_with_admission(
                        title_index,
                        title_root,
                        "TTL",
                        type,
                        expected_title,
                        "opencode",
                        parent);
                    auto compact_read = title_store.read(title_created.path);
                    expect(
                        compact_read.title == expected_title,
                        "compact create title should round-trip without transport or serialization quotes");

                    set_ready_fields(compact_read);
                    title_store.write(compact_read);
                    const auto full_read = title_store.read(title_created.path);
                    expect(
                        full_read.title == expected_title,
                        "full Ready-field rewrite should preserve the exact compact-create title value");
                    expect(
                        full_read.title == compact_read.title,
                        "compact and full Ready paths should expose byte-equivalent canonical title values");
                    if (parent) {
                        expect(
                            full_read.parent && *full_read.parent == *parent,
                            "parented Epic title round-trip should preserve hierarchy");
                    }
                }

                const auto plain_text = read_text(
                    title_store.find_item_path_by_id("TTL-TSK-0001").value());
                expect(
                    plain_text.find("title: Plain compact create title") != std::string::npos,
                    "plain compact title should not retain unnecessary serialization quotes");
            }
            std::filesystem::remove_all(title_root);

            auto subtask_created = create_item_with_admission(index, root, "TST", ItemType::SubTask, "Native subtask smoke", "opencode", created.id);
            expect(subtask_created.id.rfind("TST-SUBTSK-", 0) == 0, "created subtask should use SUBTSK prefix");
            expect_throws_contains(
                [&]() {
                    (void)create_item_with_admission(
                        index, root, "TST", ItemType::SubTask,
                        "Missing parent must reject before allocation", "opencode",
                        "TST-TSK-9999");
                },
                "Parent item not found",
                "item create must reject a missing parent before reserving an id");
            expect(
                subtask_created.path.parent_path().parent_path().filename().string() == "subtask",
                "created subtask should be stored under items/subtask");
            auto subtask_exact_path = store.find_item_path_by_id(subtask_created.id);
            expect(subtask_exact_path.has_value(), "subtask exact id lookup should resolve deterministic bucket path");
            expect(subtask_exact_path->filename() == subtask_created.path.filename(), "subtask exact lookup should return created path");
            auto subtask_read = store.read(subtask_created.path);
            expect(subtask_read.type == ItemType::SubTask, "created subtask should round-trip with SubTask type");
            expect(subtask_read.parent && *subtask_read.parent == created.id, "created subtask should preserve Task parent ref");
            auto subtask_queried = index.query_items(ItemType::SubTask, std::nullopt);
            expect(subtask_queried.size() == 1, "subtask item should appear in index query");
            expect(subtask_queried.front().id == subtask_created.id, "subtask index query should return created subtask");
            RefResolver subtask_resolver(store);
            auto resolved_subtask = subtask_resolver.resolve(subtask_created.id);
            expect(resolved_subtask.id == subtask_created.id, "SUBTSK ref should resolve through RefResolver");
            auto resolved_many = subtask_resolver.resolve_many({created.id, subtask_created.id});
            expect(resolved_many.size() == 2, "resolve_many should include SubTask refs");

            auto task_parent_for_subtask = store.read(created.path);
            set_ready_fields(task_parent_for_subtask);
            task_parent_for_subtask.state = ItemState::Ready;
            store.write(task_parent_for_subtask);
            index.index_item(task_parent_for_subtask);
            set_ready_fields(subtask_read);
            subtask_read.state = ItemState::Ready;
            store.write(subtask_read);
            index.index_item(subtask_read);
            auto subtask_admission = WorkitemOps::evaluate_work_order_admission(root, subtask_created.id, std::string("implementation"));
            expect(subtask_admission.admitted, "subtask implementation admission should be allowed");
            expect(subtask_admission.reason_code == "item_intent_allowed", "subtask admission should use executable item reason code");
            auto subtask_update = WorkitemOps::update_state(index, root, subtask_created.id, ItemState::InProgress, "opencode");
            expect(subtask_update.worklog_appended, "subtask state update should append worklog");
            expect(subtask_update.parent_synced, "Task parent should sync when SubTask starts execution");
            expect(!diagnostics_contain(subtask_update, "same-level"), "Task->SubTask should not emit same-level hierarchy warnings");
            auto subtask_after_update = store.read(subtask_created.path);
            expect(subtask_after_update.state == ItemState::InProgress, "subtask should transition to InProgress");
            auto task_parent_after_subtask = store.read(created.path);
            expect(task_parent_after_subtask.state == ItemState::InProgress, "Task parent should transition to InProgress for active SubTask child");
            task_parent_after_subtask.state = ItemState::Ready;
            store.write(task_parent_after_subtask);
            index.index_item(task_parent_after_subtask);
            auto subtask_review_without_parent_sync = WorkitemOps::update_state(
                index,
                root,
                subtask_created.id,
                ItemState::Review,
                "opencode",
                std::string("Manual replan keeps the parent Ready."),
                std::nullopt,
                false,
                false);
            expect(
                subtask_review_without_parent_sync.worklog_appended,
                "no-sync-parent update should still persist the child transition");
            expect(
                !subtask_review_without_parent_sync.parent_synced,
                "no-sync-parent update should report that parent synchronization was skipped");
            auto task_parent_after_no_sync = store.read(created.path);
            expect(
                task_parent_after_no_sync.state == ItemState::Ready,
                "no-sync-parent update should leave an eligible parent unchanged");
            auto subtask_after_no_sync = store.read(subtask_created.path);
            expect(
                subtask_after_no_sync.state == ItemState::Review,
                "no-sync-parent update should not skip child persistence");
            expect(
                !std::filesystem::exists(root / "views" / "Dashboard_" "PlainMarkdown_Active.md") &&
                    !std::filesystem::exists(root / "views" / "Dashboard_" "PlainMarkdown_New.md") &&
                    !std::filesystem::exists(root / "views" / "Dashboard_" "PlainMarkdown_Done.md"),
                "work item mutations should not generate plain Markdown dashboards");

            auto invalid_parent_feature = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Feature,
                "Invalid subtask parent feature",
                "opencode");
            expect_throws_contains(
                [&]() {
                    WorkitemOps::remap_parent(index, root, subtask_created.id, invalid_parent_feature.id, "opencode");
                },
                "hierarchy.parent_type_invalid",
                "subtask reparent should reject non-Task parents");
            expect_throws_contains(
                [&]() {
                    WorkitemOps::remap_parent(index, root, subtask_created.id, subtask_created.id, "opencode");
                },
                "hierarchy.parent_type_invalid",
                "subtask reparent should reject self parent before mutation");
            auto subtask_after_rejected_parent = store.read(subtask_created.path);
            expect(subtask_after_rejected_parent.parent && *subtask_after_rejected_parent.parent == created.id,
                "rejected subtask reparent should preserve original Task parent");

            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::create_item(index, root, "TST", ItemType::Task, "Missing duplicate admission", "opencode", std::nullopt, "P2", {}, "general", "backlog", std::nullopt, std::nullopt, "", "", {});
                },
                "duplicate_admission.search_query_required",
                "create should fail closed without duplicate admission evidence");
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::create_item(index, root, "TST", ItemType::Task, "Unread duplicate candidate", "opencode", std::nullopt, "P2", {}, "general", "backlog", std::nullopt, std::nullopt, "", "", duplicate_admission("Unread duplicate candidate", {created.id}));
                },
                "duplicate_admission.candidate_unread",
                "create should require candidate read evidence");
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::create_item(index, root, "TST", ItemType::Task, "Duplicate candidate without override", "opencode", std::nullopt, "P2", {}, "general", "backlog", std::nullopt, std::nullopt, "", "", duplicate_admission("Duplicate candidate without override", {created.id}, {created.id}));
                },
                "duplicate_admission.override_required",
                "create should require override when duplicate candidates exist");
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::create_item(index, root, "TST", ItemType::Task, "Duplicate override without rationale", "opencode", std::nullopt, "P2", {}, "general", "backlog", std::nullopt, std::nullopt, "", "", duplicate_admission("Duplicate override without rationale", {created.id}, {created.id}, true));
                },
                "duplicate_admission.rationale_required",
                "create override should require rationale");
            auto allocation_collision = store.create("TST", ItemType::Task, "Existing allocation collision", 2);
            store.write(allocation_collision);
            kano::backlog_core::ItemIdLookupDiagnostics collision_lookup;
            expect(store.find_item_paths_by_id(allocation_collision.id, &collision_lookup).size() == 1, "collision fixture should be discoverable by canonical id");
            expect(collision_lookup.candidate_files_read == 1, "collision lookup should read only the matching filename candidate");
            kano::backlog_core::ItemIdLookupDiagnostics missing_lookup;
            expect(store.find_item_paths_by_id("TST-TSK-9999", &missing_lookup).empty(), "missing id lookup should return no paths");
            expect(missing_lookup.item_files_scanned > 0, "missing id lookup should inspect canonical filenames");
            expect(missing_lookup.candidate_files_read == 0, "missing id lookup should not open unrelated item frontmatter");
            auto recovered_collision = WorkitemOps::create_item(index, root, "TST", ItemType::Task, "Allocator collision should recover", "opencode", std::nullopt, "P2", {}, "general", "backlog", std::nullopt, std::nullopt, "", "", duplicate_admission("Allocator collision should recover"));
            expect(recovered_collision.id == "TST-TSK-0003", "stale allocator should advance past the maximum canonical filename id");
            expect(!std::filesystem::exists(root / "_meta" / "duplicate-admission" / (allocation_collision.id + ".json")),
                "allocation collision should not write duplicate admission receipt");
            auto duplicate_identity = store.create("TST", ItemType::Task, "Duplicate identity fixture", 2);
            duplicate_identity.id = allocation_collision.id;
            duplicate_identity.file_path = root / "items" / "feature" / "9900" / (allocation_collision.id + "_duplicate-identity-fixture.md");
            store.write(duplicate_identity);
            kano::backlog_core::ItemIdLookupDiagnostics duplicate_lookup;
            expect(store.find_item_paths_by_id(allocation_collision.id, &duplicate_lookup).size() == 2, "duplicate identity fixture should report both active paths across product directories");
            expect(duplicate_lookup.candidate_files_read == 2, "duplicate lookup should read only canonical filename candidates");
            expect(!store.find_item_path_by_id(allocation_collision.id).has_value(), "ambiguous bare id lookup should not return an arbitrary path");
            RefResolver duplicate_resolver(store);
            expect_throws_contains(
                [&]() {
                    (void)duplicate_resolver.resolve(allocation_collision.id);
                },
                "Ambiguous reference",
                "ambiguous bare item id should fail closed");
            auto resolved_by_uid = duplicate_resolver.resolve(allocation_collision.uid);
            expect(resolved_by_uid.uid == allocation_collision.uid, "UID lookup should remain available for duplicate-id recovery");
            auto uid_recovery_update = WorkitemOps::update_state(index, root, allocation_collision.uid, ItemState::InProgress, "opencode", std::string("UID recovery transition"), std::nullopt, true, true);
            expect(uid_recovery_update.id == allocation_collision.id, "UID-based state update should preserve duplicated bare id while targeting one file");
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::remap_id(index, root, created.uid, allocation_collision.id, "opencode");
                },
                "duplicate_item_id.remap_target_exists",
                "remap should fail closed when target bare id already exists");

            const auto ambiguous_reference_path = root / "artifacts" / "duplicate-remap-reference.md";
            write_text(ambiguous_reference_path, "Ambiguous reference: " + allocation_collision.id + "\n");
            const auto duplicate_peer_before = read_text(allocation_collision.file_path.value());
            const auto duplicate_remap = WorkitemOps::remap_id(
                index, root, duplicate_identity.uid, "TST-TSK-0900", "opencode");
            expect(duplicate_remap.updated_files == 1,
                "UID-selected duplicate remap should update only the selected canonical item");
            expect(store.read(duplicate_remap.new_path).id == "TST-TSK-0900",
                "UID-selected duplicate remap should assign the requested ID");
            expect(read_text(allocation_collision.file_path.value()) == duplicate_peer_before,
                "UID-selected duplicate remap should preserve the collision peer byte-for-byte");
            expect(read_text(ambiguous_reference_path).find(allocation_collision.id) != std::string::npos,
                "UID-selected duplicate remap should preserve ambiguous references for review");
            expect(store.find_item_paths_by_id(allocation_collision.id).size() == 1,
                "UID-selected duplicate remap should leave one canonical owner of the old ID");

            auto unique_remap_item = store.create("TST", ItemType::Task, "Unique remap fixture", 901);
            store.write(unique_remap_item);
            const auto unique_reference_path = root / "artifacts" / "unique-remap-reference.md";
            write_text(unique_reference_path, "Unique reference: " + unique_remap_item.id + "\n");
            const auto unique_remap = WorkitemOps::remap_id(
                index, root, unique_remap_item.uid, "TST-TSK-0902", "opencode");
            expect(unique_remap.updated_files == 2,
                "unique-ID remap should keep updating unambiguous references");
            expect(read_text(unique_reference_path).find("TST-TSK-0902") != std::string::npos,
                "unique-ID remap should rewrite its references");

            auto override_created = WorkitemOps::create_item(index, root, "TST", ItemType::Task, "Duplicate override with rationale", "opencode", std::nullopt, "P2", {}, "general", "backlog", std::nullopt, std::nullopt, "", "", duplicate_admission("Duplicate override with rationale", {created.id}, {created.id}, true, "urgent minimal follow-up"));
            expect(std::filesystem::exists(root / "_meta" / "duplicate-admission" / (override_created.id + ".json")), "override create should write duplicate admission receipt");
            expect(read_text(override_created.path).find("Duplicate admission:") != std::string::npos, "override create should write duplicate admission worklog");

            const auto fresh_sequence_root = make_temp_root();
            CanonicalStore fresh_sequence_store(fresh_sequence_root);
            auto existing_high_id = fresh_sequence_store.create("NEW", ItemType::Bug, "Existing high id", 41);
            fresh_sequence_store.write(existing_high_id);
            BacklogIndex fresh_sequence_index(fresh_sequence_root / ".cache" / "index" / "backlog.db");
            fresh_sequence_index.initialize();
            auto first_fresh_create = create_item_with_admission(
                fresh_sequence_index, fresh_sequence_root, "NEW", ItemType::Bug, "Fresh sequence recovery", "opencode");
            expect(first_fresh_create.id == "NEW-BUG-0042", "fresh index should allocate max canonical id plus one");
            auto second_fresh_create = create_item_with_admission(
                fresh_sequence_index, fresh_sequence_root, "NEW", ItemType::Bug, "Warm sequence allocation", "opencode");
            expect(second_fresh_create.id == "NEW-BUG-0043", "repaired sequence should remain monotonic on the fast path");

            const auto shared_git_fixture = make_temp_root() / "shared-git";
            {
                // Keep fixture-local SQLite handles scoped before Windows cleanup.
                const auto main_repo = shared_git_fixture / "main";
                const auto other_repo = shared_git_fixture / "other";
                const auto common_git_dir = main_repo / ".git";
                const auto linked_git_dir = common_git_dir / "worktrees" / "other";
                const auto main_product = main_repo / "products" / "shared-product";
                const auto other_product = other_repo / "products" / "shared-product";
                std::filesystem::create_directories(main_product / "items");
                std::filesystem::create_directories(other_product / "items");
                std::filesystem::create_directories(linked_git_dir);
                std::filesystem::create_directories(other_repo);
                {
                    std::ofstream git_file(other_repo / ".git");
                    git_file << "gitdir: " << linked_git_dir.string() << "\n";
                }
                {
                    std::ofstream common_dir_file(linked_git_dir / "commondir");
                    common_dir_file << "../..\n";
                    std::ofstream gitdir_file(linked_git_dir / "gitdir");
                    gitdir_file << (other_repo / ".git").string() << "\n";
                }
                BacklogIndex main_worktree_index(main_product / ".cache" / "index" / "backlog.db");
                BacklogIndex other_worktree_index(other_product / ".cache" / "index" / "backlog.db");
                auto main_reserved = create_item_with_admission(
                    main_worktree_index, main_product, "SHR", ItemType::Task, "Main worktree reservation", "opencode");
                auto other_reserved = create_item_with_admission(
                    other_worktree_index, other_product, "SHR", ItemType::Task, "Linked worktree reservation", "opencode");
                expect(main_reserved.id == "SHR-TSK-0001", "first worktree should reserve the initial shared id");
                expect(other_reserved.id == "SHR-TSK-0002", "linked worktree must observe the Git-common-dir reservation");
                expect(
                    std::filesystem::exists(common_git_dir / "kano" / "backlog-id-reservations.db"),
                    "shared reservations should live under the Git common directory");
                auto concurrent_main = std::async(std::launch::async, [&]() {
                    BacklogIndex concurrent_index(main_product / ".cache" / "index" / "concurrent-main.db");
                    return create_item_with_admission(
                        concurrent_index, main_product, "SHR", ItemType::Bug, "Concurrent main reservation", "opencode");
                });
                auto concurrent_other = std::async(std::launch::async, [&]() {
                    BacklogIndex concurrent_index(other_product / ".cache" / "index" / "concurrent-other.db");
                    return create_item_with_admission(
                        concurrent_index, other_product, "SHR", ItemType::Bug, "Concurrent linked reservation", "opencode");
                });
                const auto concurrent_main_id = concurrent_main.get().id;
                const auto concurrent_other_id = concurrent_other.get().id;
                expect(concurrent_main_id != concurrent_other_id, "concurrent worktree creators must receive distinct shared ids");
                expect(
                    (concurrent_main_id == "SHR-BUG-0001" && concurrent_other_id == "SHR-BUG-0002") ||
                    (concurrent_main_id == "SHR-BUG-0002" && concurrent_other_id == "SHR-BUG-0001"),
                    "concurrent shared reservations should remain a gap-free monotonic pair");
                BacklogIndex reservation_inspection(common_git_dir / "kano" / "backlog-id-reservations.db");
                const int abandoned_number = reservation_inspection.reserve_next_number("SHR", "ISS", "crashed-test-owner");
                const auto stale_diagnostics = reservation_inspection.stale_reservation_diagnostics("SHR", "ISS", 0);
                expect(abandoned_number == 1, "abandoned reservation fixture should reserve the first issue id");
                expect(stale_diagnostics.size() == 1, "uncommitted reservation should have bounded stale diagnostics");
                expect(stale_diagnostics.front().find("owner=crashed-test-owner") != std::string::npos,
                    "stale reservation diagnostics should identify the bounded owner");
                expect(stale_diagnostics.front().find("recovery=allocate-next-id-without-reusing-reservation") != std::string::npos,
                    "stale reservation diagnostics should prescribe non-reuse recovery");
            }
            std::filesystem::remove_all(shared_git_fixture.parent_path());

            const auto symlink_root = make_temp_root();
            const auto symlink_escape = symlink_root.parent_path() / (symlink_root.filename().string() + "-receipt-escape");
            std::filesystem::remove_all(symlink_root / "_meta");
            std::filesystem::create_directories(symlink_escape);
            std::error_code symlink_error;
            std::filesystem::create_directory_symlink(symlink_escape, symlink_root / "_meta", symlink_error);
            if (!symlink_error) {
                BacklogIndex symlink_index(symlink_root / ".cache" / "index" / "backlog.db");
                symlink_index.initialize();
                expect_throws_contains(
                    [&]() {
                        (void)create_item_with_admission(symlink_index, symlink_root, "TST", ItemType::Task, "Receipt symlink escape", "opencode");
                    },
                    "duplicate_admission.receipt_path_escape",
                    "duplicate admission receipt should reject _meta symlink escape");
            }
            std::filesystem::remove_all(symlink_root);
            std::filesystem::remove_all(symlink_escape);

            auto exact_path = store.find_item_path_by_id(created.id);
            expect(exact_path.has_value(), "exact id lookup should resolve deterministic bucket path");
            expect(exact_path->filename() == created.path.filename(), "exact id lookup should return created item path");
            auto metadata_only = store.read_metadata(created.path);
            expect(metadata_only.id == created.id, "metadata-only read should preserve id");
            expect(metadata_only.worklog.empty(), "metadata-only read should not parse body worklog");

            auto intent_roundtrip = store.read(created.path);
            intent_roundtrip.work_intent = "investigation";
            intent_roundtrip.execution_mode = "no-code";
            intent_roundtrip.result_contract = "decision-record";
            intent_roundtrip.evidence_requirement = "notes-and-links";
            intent_roundtrip.follow_up_policy = "create-implementation-ticket-if-needed";
            intent_roundtrip.no_go_or_defer_policy = "record-no-change-rationale";
            intent_roundtrip.intent_author = "human-requester";
            intent_roundtrip.intent_source = "chat-session";
            intent_roundtrip.intent_owner = "maintainer-owner";
            intent_roundtrip.intent_rationale = "Preserve why the request should remain durable";
            intent_roundtrip.intent_reviewers = {"reviewer-a", "reviewer-b"};
            intent_roundtrip.intent_provenance_refs = {"chat://session/123", "doc://decision-log"};
            intent_roundtrip.intent_conflicts_with = {"TST-TSK-0098"};
            intent_roundtrip.intent_supersedes = {"TST-TSK-0097"};
            store.write(intent_roundtrip);
            auto intent_roundtrip_full = store.read(created.path);
            auto intent_roundtrip_metadata = store.read_metadata(created.path);
            expect(intent_roundtrip_full.work_intent && *intent_roundtrip_full.work_intent == "investigation", "full read should round-trip work_intent metadata");
            expect(intent_roundtrip_full.execution_mode && *intent_roundtrip_full.execution_mode == "no-code", "full read should round-trip execution_mode metadata");
            expect(intent_roundtrip_full.result_contract && *intent_roundtrip_full.result_contract == "decision-record", "full read should round-trip result_contract metadata");
            expect(intent_roundtrip_metadata.work_intent && *intent_roundtrip_metadata.work_intent == "investigation", "metadata-only read should preserve work_intent");
            expect(intent_roundtrip_metadata.evidence_requirement && *intent_roundtrip_metadata.evidence_requirement == "notes-and-links", "metadata-only read should preserve evidence_requirement");
            expect(intent_roundtrip_metadata.follow_up_policy && *intent_roundtrip_metadata.follow_up_policy == "create-implementation-ticket-if-needed", "metadata-only read should preserve follow_up_policy");
            expect(intent_roundtrip_metadata.no_go_or_defer_policy && *intent_roundtrip_metadata.no_go_or_defer_policy == "record-no-change-rationale", "metadata-only read should preserve no_go_or_defer_policy");
            expect(intent_roundtrip_full.intent_author && *intent_roundtrip_full.intent_author == "human-requester", "full read should round-trip intent.author metadata");
            expect(intent_roundtrip_full.intent_source && *intent_roundtrip_full.intent_source == "chat-session", "full read should round-trip intent.source metadata");
            expect(intent_roundtrip_full.intent_owner && *intent_roundtrip_full.intent_owner == "maintainer-owner", "full read should round-trip intent.owner metadata");
            expect(intent_roundtrip_full.intent_rationale && *intent_roundtrip_full.intent_rationale == "Preserve why the request should remain durable", "full read should round-trip intent.rationale metadata");
            expect(intent_roundtrip_full.intent_reviewers.size() == 2 && intent_roundtrip_full.intent_reviewers[1] == "reviewer-b", "full read should round-trip intent.reviewers metadata");
            expect(intent_roundtrip_full.intent_provenance_refs.size() == 2 && intent_roundtrip_full.intent_provenance_refs[1] == "doc://decision-log", "full read should round-trip intent.provenance_refs metadata");
            expect(intent_roundtrip_metadata.intent_rationale && *intent_roundtrip_metadata.intent_rationale == "Preserve why the request should remain durable", "metadata-only read should preserve intent.rationale");
            expect(intent_roundtrip_metadata.intent_reviewers.size() == 2 && intent_roundtrip_metadata.intent_reviewers[0] == "reviewer-a", "metadata-only read should preserve intent.reviewers");
            expect(intent_roundtrip_metadata.intent_provenance_refs.size() == 2 && intent_roundtrip_metadata.intent_provenance_refs[0] == "chat://session/123", "metadata-only read should preserve intent.provenance_refs");
            expect(intent_roundtrip_metadata.intent_conflicts_with.size() == 1 && intent_roundtrip_metadata.intent_conflicts_with[0] == "TST-TSK-0098", "metadata-only read should preserve intent.conflicts_with");
            expect(intent_roundtrip_metadata.intent_supersedes.size() == 1 && intent_roundtrip_metadata.intent_supersedes[0] == "TST-TSK-0097", "metadata-only read should preserve intent.supersedes");

            auto invalid_intent = intent_roundtrip_full;
            invalid_intent.work_intent = "research";
            auto schema_errors = kano::backlog_core::Validator::validate_schema(invalid_intent);
            bool saw_invalid_intent = false;
            for (const auto& error : schema_errors) {
                if (error.find("Invalid work_intent: research") != std::string::npos) {
                    saw_invalid_intent = true;
                    break;
                }
            }
            expect(saw_invalid_intent, "schema validation should reject invalid non-blank work_intent values");

            for (const auto& allowed_parent_intent : {
                "decomposition",
                "planning",
                "decision",
                "docs_only",
                "policy_contract",
                "review_admission",
                "parent_reconciliation"
            }) {
                auto valid_parent_intent = intent_roundtrip_full;
                valid_parent_intent.work_intent = allowed_parent_intent;
                expect(
                    kano::backlog_core::Validator::validate_schema(valid_parent_intent).empty(),
                    std::string("schema validation should accept parent work_intent ") + allowed_parent_intent);
            }

            auto initiative_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Initiative,
                "Initiative component smoke",
                "opencode");
            expect(initiative_created.id.rfind("TST-INIT-", 0) == 0, "created initiative should use INIT prefix");
            expect(
                initiative_created.path.parent_path().parent_path().filename().string() == "initiative",
                "created initiative should be stored under items/initiative");
            auto initiative_exact_path = store.find_item_path_by_id(initiative_created.id);
            expect(initiative_exact_path.has_value(), "initiative exact id lookup should resolve deterministic bucket path");
            auto initiative_queried = index.query_items(ItemType::Initiative, std::nullopt);
            expect(!initiative_queried.empty(), "initiative item should appear in index query");

            auto initiative_child_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Epic,
                "Initiative child admission smoke",
                "opencode",
                initiative_created.id);
            auto initiative_ready_task_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Initiative ready task admission smoke",
                "opencode",
                initiative_child_created.id);
            auto initiative_child = store.read(initiative_ready_task_created.path);
            set_ready_fields(initiative_child);
            initiative_child.state = ItemState::Ready;
            store.write(initiative_child);
            index.index_item(initiative_child);
            auto initiative_implementation_admission = WorkitemOps::evaluate_work_order_admission(root, initiative_created.id, std::string("implementation"));
            expect(!initiative_implementation_admission.admitted, "initiative implementation admission should be blocked");
            expect(initiative_implementation_admission.reason_code == "parent_implementation_blocked_candidate_children",
                "initiative implementation should route through its Epic child");
            expect(admission_has_child_recommendation(initiative_implementation_admission, initiative_child_created.id, "consider_child"),
                "initiative implementation admission should list the Epic child");
            auto initiative_epic_admission = WorkitemOps::evaluate_work_order_admission(root, initiative_child_created.id, std::string("implementation"));
            expect(initiative_epic_admission.reason_code == "parent_implementation_blocked_ready_child" &&
                admission_has_child_recommendation(initiative_epic_admission, initiative_ready_task_created.id, "route_ready_child"),
                "Epic implementation should route to its Ready Task child");

            auto issue_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Issue,
                "Unclear runtime gap smoke",
                "opencode");
            expect(issue_created.id.rfind("TST-ISS-", 0) == 0, "created id should use issue prefix");
            expect(
                issue_created.path.parent_path().parent_path().filename().string() == "issue",
                "created issue should be stored under items/issue");

            auto issue_queried = index.query_items(ItemType::Issue, std::nullopt);
            expect(!issue_queried.empty(), "issue item should appear in index query");

            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::update_state(index, root, override_created.id, ItemState::Duplicate, "opencode", std::string("duplicate without target"));
                },
                "requires --duplicate-of",
                "Duplicate transition should require duplicate_of");
            auto duplicate_update = WorkitemOps::update_state(index, root, override_created.id, ItemState::Duplicate, "opencode", std::string("duplicate with canonical target"), created.id, false);
            expect(duplicate_update.new_state == ItemState::Duplicate, "Duplicate transition should return Duplicate state");
            auto duplicate_after = store.read(override_created.path);
            expect(duplicate_after.duplicate_of && *duplicate_after.duplicate_of == created.id, "Duplicate transition should persist duplicate_of");

            auto assigned_bug_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Bug,
                "Default assignment smoke",
                "opencode",
                std::nullopt,
                "P2",
                {},
                "general",
                "backlog",
                std::optional<std::string>("koa"),
                std::optional<std::string>("reviewer-koa"),
                "inherited:product.default_assignee",
                "inherited:product.default_bug_reviewer");
            const auto assigned_bug_text = read_text(assigned_bug_created.path);
            expect(assigned_bug_text.find("owner: koa") != std::string::npos,
                   "created bug should materialize inherited owner");
            expect(assigned_bug_text.find("  reviewer: reviewer-koa") != std::string::npos,
                   "created bug should materialize inherited reviewer");
            expect(assigned_bug_text.find("  owner_source: inherited:product.default_assignee") != std::string::npos,
                   "created bug should record inherited owner source");
            expect(assigned_bug_text.find("  reviewer_source: inherited:product.default_bug_reviewer") != std::string::npos,
                   "created bug should record inherited reviewer source");

            auto issue_item = store.read(issue_created.path);
            expect(issue_item.type == ItemType::Issue, "created issue should round-trip with Issue type");
            set_ready_fields(issue_item);
            issue_item.context = "Need pre-triage capture for an unclear runtime gap.";
            issue_item.goal = "Preserve blocker and risk context before choosing task or bug remediation.";
            issue_item.risks = "Incorrect type selection could hide unresolved blocker evidence.";
            store.write(issue_item);
            index.index_item(issue_item);

            auto issue_update = WorkitemOps::update_state(
                index,
                root,
                issue_created.id,
                ItemState::InProgress,
                "opencode",
                std::string("Issue triage started"));
            expect(issue_update.worklog_appended, "issue state update should append worklog");
            auto issue_after_update = store.read(issue_created.path);
            expect(issue_after_update.state == ItemState::InProgress, "issue should transition to InProgress");
            expect(issue_after_update.worklog.back().find("Issue triage started") != std::string::npos, "issue worklog should preserve update message");
            {
                BacklogIndex reopened_index(root / ".cache" / "index" / "backlog.db");
                auto issue_after_reopen = reopened_index.query_items(ItemType::Issue, std::nullopt);
                expect(issue_after_reopen.size() == 1, "issue query should survive update-state and DB reopen");
                expect(issue_after_reopen.front().id == issue_created.id, "issue query should return the updated issue");
                expect(issue_after_reopen.front().state == ItemState::InProgress, "issue query should preserve updated state");
            }

            auto parent_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Feature,
                "Provider parent sync smoke",
                "opencode");
            auto parent_item = store.read(parent_created.path);
            set_ready_fields(parent_item);
            store.write(parent_item);
            index.index_item(parent_item);

            auto child_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Provider child state smoke",
                "opencode",
                parent_created.id);
            auto child_item = store.read(child_created.path);
            set_ready_fields(child_item);
            child_item.state = ItemState::Ready;
            store.write(child_item);
            index.index_item(child_item);

            auto proposed_child_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Provider proposed child admission smoke",
                "opencode",
                parent_created.id);

            auto parent_missing_intent_admission = WorkitemOps::evaluate_work_order_admission(root, parent_created.id);
            expect(!parent_missing_intent_admission.admitted, "parent admission without explicit intent should be blocked");
            expect(parent_missing_intent_admission.requires_explicit_intent, "parent admission without intent should require explicit intent");
            expect(parent_missing_intent_admission.reason_code == "parent_explicit_intent_required", "parent missing intent should use explicit-intent reason code");
            expect(!parent_missing_intent_admission.starts_agent, "read-only parent admission should not start agents");
            expect(!parent_missing_intent_admission.dispatches_work, "read-only parent admission should not dispatch work");

            auto parent_ambiguous_intent_admission = WorkitemOps::evaluate_work_order_admission(root, parent_created.id, std::string("auto"));
            expect(!parent_ambiguous_intent_admission.admitted, "parent admission with ambiguous intent should be blocked");
            expect(parent_ambiguous_intent_admission.requires_explicit_intent, "parent ambiguous intent should require explicit intent");

            for (const auto& allowed_parent_intent : {
                "decomposition",
                "planning",
                "decision",
                "docs_only",
                "policy_contract",
                "review_admission"
            }) {
                auto allowed_parent_admission = WorkitemOps::evaluate_work_order_admission(root, parent_created.id, std::string(allowed_parent_intent));
                expect(allowed_parent_admission.admitted, std::string("parent ") + allowed_parent_intent + " admission should be allowed");
                expect(allowed_parent_admission.reason_code == "parent_intent_allowed", std::string("parent ") + allowed_parent_intent + " should use allowed reason code");
                expect(allowed_parent_admission.would_create_work_order, std::string("allowed parent ") + allowed_parent_intent + " should report would_create_work_order");
                expect(allowed_parent_admission.would_dispatch, std::string("allowed parent ") + allowed_parent_intent + " should report would_dispatch");
                expect(!allowed_parent_admission.starts_agent, std::string("parent ") + allowed_parent_intent + " diagnostic should not start agents");
                expect(!allowed_parent_admission.dispatches_work, std::string("parent ") + allowed_parent_intent + " diagnostic should not dispatch work");
            }

            auto parent_reconciliation_admission = WorkitemOps::evaluate_work_order_admission(root, parent_created.id, std::string("parent_reconciliation"));
            expect(parent_reconciliation_admission.admitted, "parent reconciliation should be allowed for evidence/worklog/state summary");
            expect(parent_reconciliation_admission.message.find("evidence, worklog, or state-summary") != std::string::npos,
                "parent reconciliation message should state conservative non-source boundary");
            auto parent_reconciliation_source_admission = WorkitemOps::evaluate_work_order_admission(root, parent_created.id, std::string("parent_reconciliation"), true);
            expect(!parent_reconciliation_source_admission.admitted, "source-changing parent reconciliation should be blocked");
            expect(parent_reconciliation_source_admission.reason_code == "parent_reconciliation_source_changes_blocked",
                "source-changing parent reconciliation should explain reconciliation source boundary");
            expect(admission_has_child_recommendation(parent_reconciliation_source_admission, child_created.id, "route_ready_child"),
                "source-changing parent reconciliation should still list ready child candidates");

            auto parent_implementation_admission = WorkitemOps::evaluate_work_order_admission(root, parent_created.id, std::string("implementation"));
            expect(!parent_implementation_admission.admitted, "parent implementation admission should be blocked");
            expect(parent_implementation_admission.reason_code == "parent_implementation_blocked_ready_child", "ready child should be preferred over parent implementation");
            expect(admission_has_child_recommendation(parent_implementation_admission, child_created.id, "route_ready_child"),
                "parent implementation admission should list ready child route recommendation");
            expect(admission_has_child_recommendation(parent_implementation_admission, proposed_child_created.id, "ready_gate_child"),
                "parent implementation admission should list proposed child Ready-gate recommendation");
            expect(parent_implementation_admission.candidate_children.size() >= 2, "parent implementation admission should list candidate children");
            expect(parent_implementation_admission.candidate_children[0].id < parent_implementation_admission.candidate_children[1].id,
                "candidate children should be sorted deterministically by id");

            auto no_child_parent_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Feature,
                "No child parent admission smoke",
                "opencode");
            auto no_child_parent_admission = WorkitemOps::evaluate_work_order_admission(root, no_child_parent_created.id, std::string("implementation"));
            expect(!no_child_parent_admission.admitted, "parent implementation without children should be blocked");
            expect(no_child_parent_admission.reason_code == "parent_implementation_blocked_decompose", "parent without children should recommend decomposition");
            expect(no_child_parent_admission.message.find("decompose") != std::string::npos, "parent without children should mention decomposition");

            auto proposed_only_parent_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Feature,
                "Proposed only parent admission smoke",
                "opencode");
            auto proposed_only_child_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Proposed only child admission smoke",
                "opencode",
                proposed_only_parent_created.id);
            auto proposed_only_parent_admission = WorkitemOps::evaluate_work_order_admission(root, proposed_only_parent_created.id, std::string("implementation"));
            expect(!proposed_only_parent_admission.admitted, "parent implementation with proposed child should be blocked");
            expect(proposed_only_parent_admission.reason_code == "parent_implementation_blocked_ready_gate_child", "proposed child should route through Ready gate before execution");
            expect(admission_has_child_recommendation(proposed_only_parent_admission, proposed_only_child_created.id, "ready_gate_child"),
                "parent implementation should recommend Ready gating for proposed child");

            auto task_admission = WorkitemOps::evaluate_work_order_admission(root, child_created.id, std::string("implementation"));
            expect(task_admission.admitted, "task implementation admission should remain allowed");
            expect(task_admission.would_create_work_order, "task implementation should report would_create_work_order");
            expect(task_admission.would_dispatch, "task implementation should report would_dispatch");
            expect(!task_admission.starts_agent, "task admission diagnostic should not start agents");
            expect(!task_admission.dispatches_work, "task admission diagnostic should not dispatch work");
            expect(WorkitemOps::evaluate_work_order_admission(root, issue_created.id, std::string("implementation")).admitted,
                "issue implementation admission should remain allowed");
            expect(WorkitemOps::evaluate_work_order_admission(root, assigned_bug_created.id, std::string("implementation")).admitted,
                "bug implementation admission should remain allowed");

            auto epic_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Epic,
                "Intent stack epic smoke",
                "opencode");
            auto epic_item = store.read(epic_created.path);
            epic_item.context = "Epic inherited context.";
            epic_item.goal = "Epic inherited goal.";
            epic_item.non_goals = "Do not override epic boundaries.";
            epic_item.intent_amendments = "2026-06-20: Epic amendment.";
            store.write(epic_item);
            index.index_item(epic_item);

            auto feature_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Feature,
                "Intent stack feature smoke",
                "opencode",
                epic_created.id);
            auto feature_item = store.read(feature_created.path);
            feature_item.context = "Feature inherited context.";
            feature_item.goal = "Feature inherited goal.";
            feature_item.acceptance_criteria = "Feature acceptance.";
            feature_item.non_goals = "Do not skip feature scope.";
            store.write(feature_item);
            index.index_item(feature_item);

            auto epic_implementation_admission = WorkitemOps::evaluate_work_order_admission(root, epic_created.id, std::string("implementation"));
            expect(!epic_implementation_admission.admitted, "epic implementation admission should be blocked");
            expect(epic_implementation_admission.reason_code == "parent_implementation_blocked_candidate_children", "epic implementation should route to candidate child items");
            expect(admission_has_child_recommendation(epic_implementation_admission, feature_created.id, "consider_child"),
                "epic implementation admission should list feature child candidate");

            auto story_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::UserStory,
                "Intent stack story smoke",
                "opencode",
                feature_created.id);
            auto story_item = store.read(story_created.path);
            story_item.context = "Story inherited context.";
            story_item.goal = "Story inherited goal.";
            story_item.acceptance_criteria = "Story acceptance.";
            story_item.intent_amendments = "2026-06-20: Story amendment.";
            store.write(story_item);
            index.index_item(story_item);
            expect(WorkitemOps::evaluate_work_order_admission(root, story_created.id, std::string("implementation")).admitted,
                "user story implementation admission should remain allowed");

            auto stack_task_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Intent stack task smoke",
                "opencode",
                story_created.id);
            auto stack_task = store.read(stack_task_created.path);
            set_ready_fields(stack_task);
            stack_task.non_goals = "Do not mutate while resolving.";
            store.write(stack_task);
            index.index_item(stack_task);

            auto intent_stack = WorkitemOps::resolve_intent_stack(root, stack_task_created.id);
            expect(intent_stack.chain.size() == 4, "intent stack should resolve task-story-feature-epic chain");
            expect(intent_stack.chain[0].item.id == stack_task_created.id, "intent stack should start at current task");
            expect(intent_stack.chain[1].item.id == story_created.id, "intent stack should include parent story");
            expect(intent_stack.chain[2].item.id == feature_created.id, "intent stack should include parent feature");
            expect(intent_stack.chain[3].item.id == epic_created.id, "intent stack should include parent epic");
            expect(intent_stack.chain[0].role == "task", "intent stack current role should be task");
            expect(intent_stack.chain[1].role == "story", "intent stack parent role should be story");
            expect(intent_stack.warnings.empty(), "complete intent stack should not emit warnings");
            expect(intent_stack.chain[3].item.non_goals && intent_stack.chain[3].item.non_goals->find("epic boundaries") != std::string::npos,
                "intent stack should preserve ancestor non-goals");
            expect(intent_stack.chain[1].item.intent_amendments && intent_stack.chain[1].item.intent_amendments->find("Story amendment") != std::string::npos,
                "intent stack should preserve ancestor intent amendments");

            auto orphan_stack = WorkitemOps::resolve_intent_stack(root, created.id);
            expect(orphan_stack.chain.size() == 1, "orphan item stack should contain only the current item");
            expect(orphan_stack.warnings.empty(), "orphan item stack should not warn");

            auto incomplete_contract_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Incomplete non implementation contract smoke",
                "opencode");
            auto incomplete_contract = store.read(incomplete_contract_created.path);
            set_ready_fields(incomplete_contract);
            incomplete_contract.state = ItemState::InProgress;
            incomplete_contract.work_intent = "decision";
            incomplete_contract.execution_mode = "no-code";
            incomplete_contract.worklog = {"Do Not Compliance Report: ok/warn/violation none."};
            store.write(incomplete_contract);
            index.index_item(incomplete_contract);
            auto incomplete_contract_review = WorkitemOps::update_state(
                index,
                root,
                incomplete_contract_created.id,
                ItemState::Review,
                "opencode",
                std::string("Review incomplete non implementation result contract"));
            expect(incomplete_contract_review.new_state == ItemState::Review, "incomplete non-implementation contract warning should remain advisory");
            expect_diagnostic_contains(
                incomplete_contract_review,
                "InProgress->Review work intent contract: non-implementation work_intent=decision missing result_contract, evidence_requirement, follow_up_policy, no_go_or_defer_policy",
                "incomplete non-implementation result contract should warn with missing metadata fields");

            auto complete_contract_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Complete non implementation contract smoke",
                "opencode");
            auto complete_contract = store.read(complete_contract_created.path);
            set_ready_fields(complete_contract);
            complete_contract.state = ItemState::InProgress;
            complete_contract.work_intent = "investigation";
            complete_contract.execution_mode = "no-code";
            complete_contract.result_contract = "decision-record";
            complete_contract.evidence_requirement = "investigation-notes-and-links";
            complete_contract.follow_up_policy = "create-follow-up-implementation-ticket";
            complete_contract.no_go_or_defer_policy = "record-no-go-or-defer-rationale";
            complete_contract.worklog = {"Do Not Compliance Report: ok/warn/violation none."};
            store.write(complete_contract);
            index.index_item(complete_contract);
            auto complete_contract_review = WorkitemOps::update_state(
                index,
                root,
                complete_contract_created.id,
                ItemState::Review,
                "opencode",
                std::string("Review complete non implementation result contract"));
            expect_no_diagnostic_contains(
                complete_contract_review,
                "InProgress->Review work intent contract",
                "complete non-implementation result contract should not warn");

            auto inline_compliance_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Inline compliance transition evidence smoke",
                "opencode");
            auto inline_compliance_item = store.read(inline_compliance_created.path);
            set_ready_fields(inline_compliance_item);
            inline_compliance_item.state = ItemState::InProgress;
            const auto inline_compliance_worklog_size = inline_compliance_item.worklog.size();
            store.write(inline_compliance_item);
            index.index_item(inline_compliance_item);
            auto inline_compliance_review = WorkitemOps::update_state(
                index,
                root,
                inline_compliance_created.id,
                ItemState::Review,
                "opencode",
                std::string("# Do Not Compliance Report\n- Task completion: OK"));
            expect_no_diagnostic_contains(
                inline_compliance_review,
                "no Do Not Compliance Report evidence detected",
                "inline transition compliance evidence should satisfy the Review diagnostic");
            const auto inline_compliance_stored = store.read(inline_compliance_created.path);
            std::size_t inline_compliance_heading_count = 0;
            for (const auto& entry : inline_compliance_stored.worklog) {
                if (entry.find("# Do Not Compliance Report") != std::string::npos) {
                    ++inline_compliance_heading_count;
                }
            }
            expect(
                inline_compliance_stored.worklog.size() > inline_compliance_worklog_size &&
                    inline_compliance_heading_count == 1,
                "inline transition compliance evidence should be appended exactly once");

            auto missing_compliance_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Missing transition report evidence smoke",
                "opencode");
            auto missing_compliance_item = store.read(missing_compliance_created.path);
            set_ready_fields(missing_compliance_item);
            missing_compliance_item.state = ItemState::InProgress;
            store.write(missing_compliance_item);
            index.index_item(missing_compliance_item);
            auto missing_compliance_review = WorkitemOps::update_state(
                index,
                root,
                missing_compliance_created.id,
                ItemState::Review,
                "opencode",
                std::string("Implementation finished without the required report"));
            expect_diagnostic_contains(
                missing_compliance_review,
                "no Do Not Compliance Report evidence detected",
                "Review transition without compliance evidence should retain the warning");

            const auto create_review_task = [&](const std::string& title,
                                                const std::vector<std::string>& worklog,
                                                std::optional<std::string> amendments = std::nullopt) {
                auto convergence_created = create_item_with_admission(
                    index,
                    root,
                    "TST",
                    ItemType::Task,
                    title,
                    "opencode");
                auto convergence_item = store.read(convergence_created.path);
                set_ready_fields(convergence_item);
                convergence_item.state = ItemState::Review;
                convergence_item.worklog = worklog;
                convergence_item.intent_amendments = amendments;
                store.write(convergence_item);
                index.index_item(convergence_item);
                return convergence_created.id;
            };

            const auto close_review_task = [&](const std::string& item_id) {
                return WorkitemOps::update_state(
                    index,
                    root,
                    item_id,
                    ItemState::Done,
                    "opencode",
                    std::string("Done branch convergence smoke"));
            };

            const std::string complete_convergence =
                "Branch convergence: target=main; implementation_commit=abc1234; "
                "reachable_from_target=true; remote_publication=origin/main";

            const auto incidental_violation_id = create_review_task(
                "Incidental violation wording smoke",
                {
                    "Negative validation fixtures exercise manifest violations without intent drift.",
                    complete_convergence
                });
            auto incidental_violation_done = close_review_task(incidental_violation_id);
            expect_no_diagnostic_contains(
                incidental_violation_done,
                "Review->Done intent alignment",
                "incidental negative-fixture violation wording should not trigger intent alignment warning");

            const auto canonical_template_id = create_review_task(
                "Canonical compliance template smoke",
                {
                    "Do Not Compliance: OK/WARN/VIOLATION - no active breach.",
                    complete_convergence
                });
            auto canonical_template_done = close_review_task(canonical_template_id);
            expect_no_diagnostic_contains(
                canonical_template_done,
                "Review->Done intent alignment",
                "canonical OK/WARN/VIOLATION template wording should not trigger intent alignment warning");

            const auto incidental_classifier_summary_id = create_review_task(
                "Incidental classifier terminology smoke",
                {
                    "Implementation audit: active unresolved drift is classifier terminology in this summary; "
                    "explicit resolution markers clear earlier findings.",
                    "Do Not Compliance: Task completion: OK. Intent amendments resolved: OK - none outstanding.",
                    complete_convergence
                });
            auto incidental_classifier_summary_done = close_review_task(incidental_classifier_summary_id);
            expect_no_diagnostic_contains(
                incidental_classifier_summary_done,
                "Review->Done intent alignment",
                "incidental implementation-summary classifier terminology should not trigger intent alignment warning");

            const auto active_drift_id = create_review_task(
                "Active intent drift smoke",
                {
                    "Intent Drift Finding: Do Not violation blocks Done and remains unresolved.",
                    complete_convergence
                });
            auto active_drift_done = close_review_task(active_drift_id);
            expect_diagnostic_contains(
                active_drift_done,
                "Review->Done intent alignment",
                "explicit unresolved intent drift should retain the intent alignment warning");

            const auto active_compliance_violation_id = create_review_task(
                "Active Do Not compliance violation smoke",
                {
                    "Do Not Compliance: Task completion: VIOLATION - a documented boundary remains breached.",
                    complete_convergence
                });
            auto active_compliance_violation_done = close_review_task(active_compliance_violation_id);
            expect_diagnostic_contains(
                active_compliance_violation_done,
                "Review->Done intent alignment",
                "explicit Do Not compliance violation status should retain the intent alignment warning");

            const auto active_amendment_id = create_review_task(
                "Active intent amendment smoke",
                {complete_convergence},
                std::string(
                    "correction: Unresolved violation blocks Done.\n"
                    "reason: Drift finding remains unresolved.\n"
                    "Guidance: Drift finding: resolve explicitly before Done, or create an "
                    "Intent Drift Resolution ticket if scope changed."));
            auto active_amendment_done = close_review_task(active_amendment_id);
            expect_diagnostic_contains(
                active_amendment_done,
                "Review->Done intent alignment",
                "structured intent-amend blocking evidence should retain the intent alignment warning");

            const auto resolved_drift_id = create_review_task(
                "Resolved intent drift smoke",
                {
                    "Intent Drift Finding: Do Not violation blocks Done and remains unresolved.",
                    "Intent Alignment Resolution: drift resolved; no intent violation exists.",
                    complete_convergence
                });
            auto resolved_drift_done = close_review_task(resolved_drift_id);
            expect_no_diagnostic_contains(
                resolved_drift_done,
                "Review->Done intent alignment",
                "later explicit intent resolution should clear the earlier warning evidence");

            const auto inline_resolution_id = create_review_task(
                "Inline intent resolution smoke",
                {
                    "Intent Drift Finding: Do Not violation blocks Done and remains unresolved.",
                    complete_convergence
                });
            auto inline_resolution_done = WorkitemOps::update_state(
                index,
                root,
                inline_resolution_id,
                ItemState::Done,
                "opencode",
                std::string("Intent Alignment Resolution: drift resolved; no intent violation exists."));
            expect_no_diagnostic_contains(
                inline_resolution_done,
                "Review->Done intent alignment",
                "inline transition resolution should clear the earlier warning evidence");
            const auto inline_resolution_stored = RefResolver(store).resolve(inline_resolution_id);
            std::size_t inline_resolution_count = 0;
            for (const auto& entry : inline_resolution_stored.worklog) {
                if (entry.find("Intent Alignment Resolution") != std::string::npos) {
                    ++inline_resolution_count;
                }
            }
            expect(
                inline_resolution_count == 1,
                "inline intent resolution evidence should be appended exactly once");

            const auto missing_convergence_id = create_review_task(
                "Missing branch convergence evidence smoke",
                {"Implementation finished; validation passed without branch convergence keys."});
            auto missing_convergence_done = close_review_task(missing_convergence_id);
            expect_diagnostic_contains(
                missing_convergence_done,
                "missing target branch evidence",
                "missing branch convergence evidence should warn about target/default target evidence");

            const auto embedded_target_token_id = create_review_task(
                "Embedded target token convergence evidence smoke",
                {
                    "Branch convergence: implementation_commit=abc1234; "
                    "reachable_from_target=true; remote_publication=origin/main"
                });
            auto embedded_target_token_done = close_review_task(embedded_target_token_id);
            expect_diagnostic_contains(
                embedded_target_token_done,
                "missing target branch evidence",
                "reachable_from_target should not be misread as standalone target evidence");

            const auto default_target_id = create_review_task(
                "Default target convergence evidence smoke",
                {"Branch convergence: target=repo-default; implementation_commit=abc1234; reachable_from_target=true; remote_publication=origin/main"});
            auto default_target_done = close_review_task(default_target_id);
            expect_no_diagnostic_contains(
                default_target_done,
                "Review->Done branch convergence",
                "complete default target convergence evidence should not warn");

            const auto explicit_target_id = create_review_task(
                "Explicit target convergence evidence smoke",
                {"Branch convergence: target=release/2026.06; implementation_commit=def5678; reachable_from_target=yes; remote_publication=origin/release/2026.06"});
            auto explicit_target_done = close_review_task(explicit_target_id);
            expect_no_diagnostic_contains(
                explicit_target_done,
                "Review->Done branch convergence",
                "complete explicit target convergence evidence should not warn");

            const auto descriptive_token_prose_id = create_review_task(
                "Descriptive convergence token prose smoke",
                {
                    "Implementation summary: accepted syntax includes reachable_from_target=true/yes "
                    "and remote_publication=true/yes.",
                    complete_convergence
                });
            auto descriptive_token_prose_done = close_review_task(descriptive_token_prose_id);
            expect_no_diagnostic_contains(
                descriptive_token_prose_done,
                "Review->Done branch convergence",
                "descriptive token prose should not shadow later complete convergence evidence");

            const auto descriptive_only_id = create_review_task(
                "Descriptive-only convergence token prose smoke",
                {
                    "Implementation summary: accepted syntax includes reachable_from_target=true "
                    "and remote_publication=origin/main."
                });
            auto descriptive_only_done = close_review_task(descriptive_only_id);
            expect_diagnostic_contains(
                descriptive_only_done,
                "missing reachable_from_target",
                "descriptive prose should not satisfy structured reachability evidence");
            expect_diagnostic_contains(
                descriptive_only_done,
                "missing remote_publication",
                "descriptive prose should not satisfy structured publication evidence");

            const auto legacy_complete_id = create_review_task(
                "Legacy complete convergence evidence smoke",
                {
                    "Follow-up validation: target_branch=main; implementation_commit=face123; "
                    "reachable_from_target=true; remote_publication=origin/main"
                });
            auto legacy_complete_done = close_review_task(legacy_complete_id);
            expect_no_diagnostic_contains(
                legacy_complete_done,
                "Review->Done branch convergence",
                "legacy complete key-value convergence evidence should remain accepted");

            const auto side_branch_id = create_review_task(
                "Side branch delivery without human choice smoke",
                {"Branch convergence: target=feature/side-only; implementation_commit=f00d123; reachable_from_target=true; remote_publication=origin/feature/side-only; side_branch_delivery=agent-choice"});
            auto side_branch_done = close_review_task(side_branch_id);
            expect_diagnostic_contains(
                side_branch_done,
                "side-branch delivery lacks explicit human choice",
                "side-branch-only delivery without human approval should warn");

            const auto unpublished_id = create_review_task(
                "Unpublished target convergence smoke",
                {"Branch convergence: target=main; implementation_commit=badcafe; reachable_from_target=true"});
            auto unpublished_done = close_review_task(unpublished_id);
            expect_diagnostic_contains(
                unpublished_done,
                "missing remote_publication",
                "missing target branch remote publication evidence should warn");

            const auto nested_missing_id = create_review_task(
                "Nested gitlink missing evidence smoke",
                {"Submodule update affected nested work. Branch convergence: target=main; implementation_commit=123abcd; reachable_from_target=true; remote_publication=origin/main"});
            auto nested_missing_done = close_review_task(nested_missing_id);
            expect_diagnostic_contains(
                nested_missing_done,
                "without nested_gitlink evidence",
                "nested/submodule marker without parent gitlink evidence should warn");

            const auto nested_complete_id = create_review_task(
                "Nested gitlink complete evidence smoke",
                {"Submodule update affected nested work. Branch convergence: target=main; implementation_commit=456abcd; reachable_from_target=true; remote_publication=origin/main; nested_gitlink=parent-pointer-updated"});
            auto nested_complete_done = close_review_task(nested_complete_id);
            expect_no_diagnostic_contains(
                nested_complete_done,
                "without nested_gitlink evidence",
                "nested/submodule work with nested_gitlink evidence should not warn");

            const auto blocked_convergence_id = create_review_task(
                "Blocked convergence advisory smoke",
                {"Blocked convergence: branch=feature/stuck; reason=target conflict; next=ask maintainer to choose target; blocker=KOB-TSK-0099"});
            auto blocked_convergence_done = close_review_task(blocked_convergence_id);
            expect(blocked_convergence_done.new_state == ItemState::Done, "blocked convergence warning should remain advisory only");
            expect_diagnostic_contains(
                blocked_convergence_done,
                "blocked convergence recorded; item should remain not Done",
                "blocked convergence evidence should warn that the item should remain not Done");
            expect_diagnostic_contains(
                blocked_convergence_done,
                "branch=feature/stuck; blocker=KOB-TSK-0099; reason=target conflict; next=ask maintainer to choose target",
                "blocked convergence diagnostic should retain branch, blocker, reason, and next step");

            const std::string historical_block =
                "Blocked convergence: branch=main; reason=push authorization pending; "
                "next=publish the accepted commits; blocker=user authorization";
            const auto resolved_blocked_convergence_id = create_review_task(
                "Resolved historical convergence block smoke",
                {historical_block, complete_convergence});
            auto resolved_blocked_convergence_done = close_review_task(resolved_blocked_convergence_id);
            expect_no_diagnostic_contains(
                resolved_blocked_convergence_done,
                "blocked convergence recorded",
                "later complete publication evidence should clear an earlier convergence block");

            const auto inline_resolved_convergence_id = create_review_task(
                "Inline resolved historical convergence block smoke",
                {historical_block});
            auto inline_resolved_convergence_done = WorkitemOps::update_state(
                index,
                root,
                inline_resolved_convergence_id,
                ItemState::Done,
                "opencode",
                complete_convergence);
            expect_no_diagnostic_contains(
                inline_resolved_convergence_done,
                "blocked convergence recorded",
                "complete inline publication evidence should clear an earlier convergence block");

            const auto partial_resolution_id = create_review_task(
                "Partial convergence resolution smoke",
                {
                    historical_block,
                    "Branch convergence: target=main; reachable_from_target=true; remote_publication=origin/main"
                });
            auto partial_resolution_done = close_review_task(partial_resolution_id);
            expect_diagnostic_contains(
                partial_resolution_done,
                "blocked convergence recorded",
                "partial convergence evidence should not clear an earlier convergence block");

            const auto pending_publication_id = create_review_task(
                "Pending publication convergence resolution smoke",
                {
                    historical_block,
                    "Branch convergence: target=main; implementation_commit=abc1234; "
                    "reachable_from_target=true; remote_publication=pending-authorization"
                });
            auto pending_publication_done = close_review_task(pending_publication_id);
            expect_diagnostic_contains(
                pending_publication_done,
                "blocked convergence recorded",
                "pending publication evidence should not clear an earlier convergence block");

            const auto reblocked_convergence_id = create_review_task(
                "Reblocked convergence smoke",
                {
                    historical_block,
                    complete_convergence,
                    "Blocked convergence: branch=release/stuck; reason=remote rejected update; "
                    "next=repair remote policy; blocker=KOB-BUG-0069"
                });
            auto reblocked_convergence_done = close_review_task(reblocked_convergence_id);
            expect_diagnostic_contains(
                reblocked_convergence_done,
                "branch=release/stuck; blocker=KOB-BUG-0069; reason=remote rejected update; next=repair remote policy",
                "a later convergence block should reactivate the warning with its own fields");

            auto missing_parent_task = stack_task;
            missing_parent_task.id = "TST-TSK-9997";
            missing_parent_task.uid = "019cdf6a-0000-7000-8000-000000009997";
            missing_parent_task.parent = "TST-FTR-9997";
            missing_parent_task.file_path = root / "items" / "task" / "0000" / "TST-TSK-9997_missing-parent.md";
            store.write(missing_parent_task);
            index.index_item(missing_parent_task);
            auto missing_stack = WorkitemOps::resolve_intent_stack(root, missing_parent_task.id);
            expect(missing_stack.chain.size() == 1, "missing-parent stack should keep resolved current item");
            expect(!missing_stack.warnings.empty(), "missing-parent stack should warn");
            expect(missing_stack.warnings.front().find("could not be resolved") != std::string::npos, "missing-parent warning should be explicit");

            auto path_parent_task = stack_task;
            path_parent_task.id = "TST-TSK-9996";
            path_parent_task.uid = "019cdf6a-0000-7000-8000-000000009996";
            const auto path_like_parent_ref = (root.parent_path() / "outside-root" / "items" / "feature" / "0000" / "outside.md").string();
            path_parent_task.parent = path_like_parent_ref;
            path_parent_task.file_path = root / "items" / "task" / "0000" / "TST-TSK-9996_path-parent.md";
            store.write(path_parent_task);
            index.index_item(path_parent_task);
            auto path_stack = WorkitemOps::resolve_intent_stack(root, path_parent_task.id);
            expect(path_stack.chain.size() == 1, "path-like parent stack should keep resolved current item");
            expect(!path_stack.warnings.empty(), "path-like parent stack should warn");
            expect(path_stack.warnings.front().find("path-like") != std::string::npos, "path-like parent warning should be explicit");
            expect(path_stack.warnings.front().find(path_like_parent_ref) == std::string::npos, "path-like parent warning should redact path");

            auto bounded_stack = WorkitemOps::resolve_intent_stack(root, stack_task_created.id, 2);
            expect(bounded_stack.chain.size() == 2, "bounded intent stack should stop at max depth");
            expect(!bounded_stack.warnings.empty(), "bounded intent stack should warn at depth limit");

            auto stale_parent_item = parent_item;
            stale_parent_item.file_path =
                root / "items" / "feature" / "9900" /
                (parent_created.id + "_stale-index-source.md");
            store.write(stale_parent_item);
            index.index_materialized_item(stale_parent_item, read_text(*stale_parent_item.file_path));
            std::filesystem::remove(*stale_parent_item.file_path);

            auto update_result = WorkitemOps::update_state(
                index,
                root,
                child_created.id,
                ItemState::InProgress,
                "opencode");
            expect(update_result.parent_synced, "parent should sync despite stale indexed path");

            auto synced_parent = store.read(parent_created.path);
            expect(synced_parent.state == ItemState::InProgress, "real parent should be synced to InProgress");

            auto synced_child = store.read(child_created.path);
            expect(synced_child.state == ItemState::InProgress, "child should be updated to InProgress");

            // Shared-layout regression: CLI state updates use a global backlog
            // index under _kano/backlog while mutations target a product root.
            // Parent sync must not trust a stale host-only path from that index.
            const auto shared_backlog_root = root / "_kano" / "backlog";
            const auto shared_product_root = shared_backlog_root / "products" / "kano-agent-ark-skill";
            std::filesystem::create_directories(shared_product_root / "items");
            std::filesystem::create_directories(shared_product_root / "views");
            std::filesystem::create_directories(shared_product_root / "_meta");

            BacklogIndex shared_index(shared_backlog_root / ".cache" / "index" / "backlog.db");
            shared_index.initialize();
            CanonicalStore shared_store(shared_product_root);

            auto shared_parent_created = create_item_with_admission(
                shared_index,
                shared_product_root,
                "KOA",
                ItemType::Feature,
                "KOA shared parent sync smoke",
                "opencode");
            auto shared_parent = shared_store.read(shared_parent_created.path);
            set_ready_fields(shared_parent);
            shared_store.write(shared_parent);
            shared_index.index_item(shared_parent);

            auto shared_child_created = create_item_with_admission(
                shared_index,
                shared_product_root,
                "KOA",
                ItemType::Task,
                "KOA shared child state smoke",
                "opencode",
                shared_parent_created.id);
            auto shared_child = shared_store.read(shared_child_created.path);
            set_ready_fields(shared_child);
            shared_store.write(shared_child);
            shared_index.index_item(shared_child);

            auto host_only_parent = shared_parent;
            const auto host_only_parent_path = std::filesystem::temp_directory_path() /
                "koa-host-only-backlog" /
                "products" /
                "kano-agent-ark-skill" /
                "items" /
                "feature" /
                "0000" /
                (shared_parent_created.id + "_host-only.md");
            host_only_parent.file_path = host_only_parent_path;
            write_text(host_only_parent_path, read_text(shared_parent_created.path));
            shared_index.index_materialized_item(host_only_parent, read_text(host_only_parent_path));
            std::filesystem::remove(host_only_parent_path);

            auto shared_update = WorkitemOps::update_state(
                shared_index,
                shared_product_root,
                shared_child_created.id,
                ItemState::InProgress,
                "opencode");
            expect(shared_update.parent_synced, "shared-layout parent should sync despite stale host-only index path");

            auto shared_parent_synced = shared_store.read(shared_parent_created.path);
            expect(
                shared_parent_synced.state == ItemState::InProgress,
                "shared-layout real parent should be synced under the active product root");

            external_root = root.parent_path() / (root.filename().string() + "-external");
            std::filesystem::create_directories(external_root / "items");
            std::filesystem::create_directories(external_root / "views");
            std::filesystem::create_directories(external_root / "_meta");
            CanonicalStore external_store(external_root);
            BacklogIndex external_index(external_root / ".cache" / "index" / "backlog.db");
            external_index.initialize();
            auto external_created = create_item_with_admission(
                external_index,
                external_root,
                "EXT",
                ItemType::Feature,
                "External parent must stay isolated",
                "opencode");
            auto external_parent = external_store.read(external_created.path);
            set_ready_fields(external_parent);
            external_store.write(external_parent);
            external_index.index_item(external_parent);

            auto outside_index_parent_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Feature,
                "Existing outside indexed path parent",
                "opencode");
            auto outside_index_parent = store.read(outside_index_parent_created.path);
            set_ready_fields(outside_index_parent);
            store.write(outside_index_parent);
            index.index_item(outside_index_parent);

            auto stale_existing_external_path = outside_index_parent;
            stale_existing_external_path.file_path = external_created.path;
            index.index_item(stale_existing_external_path);

            auto outside_index_child_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Existing outside indexed path child",
                "opencode",
                outside_index_parent_created.id);
            auto outside_index_child = store.read(outside_index_child_created.path);
            set_ready_fields(outside_index_child);
            store.write(outside_index_child);
            index.index_item(outside_index_child);

            auto outside_index_update = WorkitemOps::update_state(
                index,
                root,
                outside_index_child_created.id,
                ItemState::InProgress,
                "opencode");
            expect(
                outside_index_update.parent_synced,
                "parent should sync when stale indexed path points to an existing outside-root file");

            auto outside_index_parent_synced = store.read(outside_index_parent_created.path);
            expect(
                outside_index_parent_synced.state == ItemState::InProgress,
                "active parent should sync despite an existing outside-root indexed path");

            auto external_parent_after_stale_index = external_store.read(external_created.path);
            expect(
                external_parent_after_stale_index.state == ItemState::Proposed,
                "existing outside-root indexed file should not be read or mutated");

            expect_throws_contains([&] {
                (void)create_item_with_admission(index, root, "TST", ItemType::Task,
                    "Path parent must be rejected", "opencode",
                    external_created.path.string());
            }, "path-like parent ref redacted",
                "create must reject an external path parent before reserving an ID");
            auto path_parent_child = store.create("TST", ItemType::Task,
                "Path parent must be rejected", index.get_next_number("TST", "TSK"),
                external_created.path.string());
            set_ready_fields(path_parent_child);
            path_parent_child.state = ItemState::Proposed;
            store.write(path_parent_child);
            index.index_item(path_parent_child);

            std::string path_parent_diagnostic;
            bool rejected_external_parent_path = false;
            try {
                (void)WorkitemOps::update_state(
                    index,
                    root,
                    path_parent_child.id,
                    ItemState::InProgress,
                    "opencode");
            } catch (const std::exception& ex) {
                rejected_external_parent_path = true;
                path_parent_diagnostic = ex.what();
            }
            expect(rejected_external_parent_path, "path-like parent refs outside product root should be rejected");
            expect(
                path_parent_diagnostic.find("Parent item not found") != std::string::npos,
                "path-like parent rejection should emit an explicit missing-parent diagnostic");
            expect(
                path_parent_diagnostic.find("path-like parent ref redacted") != std::string::npos,
                "path-like parent rejection should redact the raw parent path");
            expect(
                path_parent_diagnostic.find(external_created.path.string()) == std::string::npos,
                "path-like parent rejection should not echo the external parent path");

            auto unchanged_external_parent = external_store.read(external_created.path);
            expect(unchanged_external_parent.state == ItemState::Proposed, "external parent should not be mutated");

            auto rejected_child = store.read(*path_parent_child.file_path);
            expect(rejected_child.state == ItemState::Proposed, "child with rejected path parent should not be updated");

            auto stale_missing_parent_ref = std::string("TST-FTR-9998");
            auto stale_missing_parent_index = outside_index_parent;
            stale_missing_parent_index.id = stale_missing_parent_ref;
            stale_missing_parent_index.uid =
                "019cdf6a-0000-7000-8000-000000009998";
            stale_missing_parent_index.file_path =
                external_root / "items" / "feature" / "9900" /
                (stale_missing_parent_ref + "_stale-index-source.md");
            external_store.write(stale_missing_parent_index);
            index.index_item(stale_missing_parent_index);
            std::filesystem::remove(*stale_missing_parent_index.file_path);

            expect_throws_contains([&] {
                (void)create_item_with_admission(index, root, "TST", ItemType::Task,
                    "Stale indexed missing parent child smoke", "opencode",
                    stale_missing_parent_ref);
            }, "Parent item not found",
                "create must reject a stale indexed parent before reserving an ID");
            auto stale_missing_child = store.create("TST", ItemType::Task,
                "Stale indexed missing parent child smoke",
                index.get_next_number("TST", "TSK"), stale_missing_parent_ref);
            set_ready_fields(stale_missing_child);
            stale_missing_child.state = ItemState::Proposed;
            store.write(stale_missing_child);
            index.index_item(stale_missing_child);

            std::string stale_missing_parent_diagnostic;
            bool rejected_stale_missing_parent = false;
            try {
                (void)WorkitemOps::update_state(
                    index,
                    root,
                    stale_missing_child.id,
                    ItemState::InProgress,
                    "opencode");
            } catch (const std::exception& ex) {
                rejected_stale_missing_parent = true;
                stale_missing_parent_diagnostic = ex.what();
            }
            expect(rejected_stale_missing_parent, "stale indexed missing parent should be rejected");
            expect(
                stale_missing_parent_diagnostic.find("stale index/path cache") != std::string::npos,
                "stale indexed missing parent diagnostic should mention stale index/path cache");
            expect(
                stale_missing_parent_diagnostic.find(
                    "indexed path no longer exists on disk") != std::string::npos,
                "stale indexed missing parent diagnostic should classify the bounded missing source");
            expect(
                stale_missing_parent_diagnostic.find(external_created.path.string()) == std::string::npos,
                "stale indexed missing parent diagnostic should not echo outside-root paths");

            // 3. Renamed/moved parent slug under active root: the index still points at
            //    the original slug path, but the file is reachable under a new slug. The
            //    identity-scan fallback must resolve the parent without trusting the
            //    stale indexed path.
            auto renamed_parent_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Feature,
                "Original renamed slug parent",
                "opencode");
            auto renamed_parent = store.read(renamed_parent_created.path);
            set_ready_fields(renamed_parent);
            store.write(renamed_parent);
            index.index_item(renamed_parent);

            std::filesystem::path renamed_parent_path = renamed_parent_created.path;
            std::filesystem::path renamed_parent_target = renamed_parent_path.parent_path() /
                (renamed_parent_created.id + "_renamed-slug-parent.md");
            std::filesystem::rename(renamed_parent_path, renamed_parent_target);

            // Re-index the renamed parent under its new path so the active store is
            // self-consistent even though the lookup path goes through the stale row.
            auto renamed_parent_after = store.read(renamed_parent_target);
            index.index_item(renamed_parent_after);

            // Plant the stale indexed row pointing at the original (now-gone) slug
            // path under the active product root. This mirrors the production
            // scenario where the cache still references the pre-rename file.
            auto stale_renamed_item = renamed_parent_after;
            stale_renamed_item.file_path = renamed_parent_path;
            store.write(stale_renamed_item);
            index.index_materialized_item(stale_renamed_item, read_text(renamed_parent_path));
            std::filesystem::remove(renamed_parent_path);

            auto renamed_child_created = create_item_with_admission(
                index,
                root,
                "TST",
                ItemType::Task,
                "Renamed slug child state smoke",
                "opencode",
                renamed_parent_created.id);
            auto renamed_child = store.read(renamed_child_created.path);
            set_ready_fields(renamed_child);
            store.write(renamed_child);
            index.index_item(renamed_child);

            auto renamed_update = WorkitemOps::update_state(
                index,
                root,
                renamed_child_created.id,
                ItemState::InProgress,
                "opencode");
            expect(renamed_update.parent_synced, "parent should sync after slug rename via identity scan");

            auto renamed_parent_synced = store.read(renamed_parent_target);
            expect(
                renamed_parent_synced.state == ItemState::InProgress,
                "renamed-slug parent should be synced to InProgress at its new path");

            // 4. Truly missing parent: no indexed path, no identity match. The
            //    diagnostic must explicitly identify the parent as missing.
            auto missing_parent_ref = std::string("TST-FTR-9999");
            expect_throws_contains([&] {
                (void)create_item_with_admission(index, root, "TST", ItemType::Task,
                    "Missing parent child smoke", "opencode", missing_parent_ref);
            }, "Parent item not found in active product root",
                "create must reject a missing parent before reserving an ID");
            auto missing_parent_child = store.create("TST", ItemType::Task,
                "Missing parent child smoke", index.get_next_number("TST", "TSK"),
                missing_parent_ref);
            set_ready_fields(missing_parent_child);
            missing_parent_child.state = ItemState::Proposed;
            store.write(missing_parent_child);
            index.index_item(missing_parent_child);

            std::string missing_parent_diagnostic;
            bool rejected_missing_parent = false;
            try {
                (void)WorkitemOps::update_state(
                    index,
                    root,
                    missing_parent_child.id,
                    ItemState::InProgress,
                    "opencode");
            } catch (const std::exception& ex) {
                rejected_missing_parent = true;
                missing_parent_diagnostic = ex.what();
            }
            expect(rejected_missing_parent, "truly missing parent should be rejected");
            expect(
                missing_parent_diagnostic.find("Parent item not found in active product root") != std::string::npos,
                "missing-parent diagnostic should explicitly identify the missing active parent");
            expect(
                missing_parent_diagnostic.find(missing_parent_ref) != std::string::npos,
                "missing-parent diagnostic should reference the unresolved parent ref");

            auto unchanged_missing_parent_child = store.read(*missing_parent_child.file_path);
            expect(
                unchanged_missing_parent_child.state == ItemState::Proposed,
                "child with truly missing parent should not be updated");

            auto planned_fixture = store.create("TST", ItemType::Task, "Legacy planned start fixture", 950);
            set_ready_fields(planned_fixture);
            planned_fixture.state = ItemState::Planned;
            store.write(planned_fixture);
            index.index_item(planned_fixture);

            const auto planned_update = WorkitemOps::update_state(
                index,
                root,
                planned_fixture.id,
                ItemState::InProgress,
                "opencode",
                std::string("Start legacy planned work"));
            expect(planned_update.old_state == ItemState::Planned, "planned update should preserve the source state");
            expect(planned_update.new_state == ItemState::InProgress, "planned update should target InProgress");
            expect(store.read(*planned_fixture.file_path).state == ItemState::InProgress,
                "workitem update-state should persist Planned -> InProgress");

            auto incomplete_planned_fixture = store.create("TST", ItemType::Task, "Incomplete planned start fixture", 951);
            incomplete_planned_fixture.state = ItemState::Planned;
            store.write(incomplete_planned_fixture);
            index.index_item(incomplete_planned_fixture);
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::update_state(
                        index,
                        root,
                        incomplete_planned_fixture.id,
                        ItemState::InProgress,
                        "opencode");
                },
                "is not Ready",
                "planned update-state should preserve the Ready gate");

            auto raw_incomplete_fixture = store.create("TST", ItemType::Task, "Raw incomplete start fixture", 952);
            raw_incomplete_fixture.state = ItemState::Planned;
            store.write(raw_incomplete_fixture);
            index.index_item(raw_incomplete_fixture);
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::transition_state_action(
                        root,
                        raw_incomplete_fixture.id,
                        kano::backlog_core::StateAction::Start,
                        std::string("opencode"));
                },
                "is not Ready",
                "raw start operation should reject an incomplete item");
            expect(
                store.read(*raw_incomplete_fixture.file_path).state == ItemState::Planned,
                "rejected raw start should not mutate the item");

            const auto forced_raw_fixture_update = WorkitemOps::update_state(
                index,
                root,
                raw_incomplete_fixture.id,
                ItemState::InProgress,
                "opencode",
                std::string("Explicitly bypass the Ready gate"),
                std::nullopt,
                true);
            expect(
                forced_raw_fixture_update.old_state == ItemState::Planned &&
                    forced_raw_fixture_update.new_state == ItemState::InProgress &&
                    forced_raw_fixture_update.worklog_appended,
                "forced update-state should still bypass the Ready gate");
            expect(
                store.read(*raw_incomplete_fixture.file_path).state == ItemState::InProgress,
                "forced update-state should persist an incomplete item start");

            auto raw_ready_fixture = store.create("TST", ItemType::Task, "Raw Ready start fixture", 953);
            set_ready_fields(raw_ready_fixture);
            raw_ready_fixture.state = ItemState::Ready;
            store.write(raw_ready_fixture);
            const auto raw_started = WorkitemOps::transition_state_action(
                root,
                raw_ready_fixture.id,
                kano::backlog_core::StateAction::Start,
                std::string("opencode"),
                std::string("Start through raw state operation"));
            expect(raw_started.state == ItemState::InProgress, "raw start operation should accept a Ready item");
            expect(
                store.read(*raw_ready_fixture.file_path).state == ItemState::InProgress,
                "accepted raw start should persist InProgress state");

            auto review_fixture = store.create("TST", ItemType::Task, "Audited target-state reopen fixture", 954);
            set_ready_fields(review_fixture);
            review_fixture.state = ItemState::Review;
            review_fixture.worklog.push_back("2026-07-22 10:00 [agent=reviewer] Existing review evidence.");
            store.write(review_fixture);
            index.index_item(review_fixture);

            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::update_state(
                        index,
                        root,
                        review_fixture.id,
                        ItemState::InProgress,
                        "opencode");
                },
                "rationale",
                "target-state reopen should require an explicit rationale");
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::update_state(
                        index,
                        root,
                        review_fixture.id,
                        ItemState::InProgress,
                        "opencode",
                        std::nullopt,
                        std::nullopt,
                        true);
                },
                "rationale",
                "force should not bypass target-state reopen rationale validation");
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::update_state(
                        index,
                        root,
                        review_fixture.id,
                        ItemState::InProgress,
                        "   ",
                        std::string("Acceptance criteria remain unmet."));
                },
                "agent",
                "target-state reopen should require a non-empty agent");

            const auto review_reopened = WorkitemOps::update_state(
                index,
                root,
                review_fixture.id,
                ItemState::InProgress,
                "opencode",
                std::string("Acceptance criteria remain unmet."));
            expect(
                review_reopened.old_state == ItemState::Review &&
                    review_reopened.new_state == ItemState::InProgress &&
                    review_reopened.worklog_appended,
                "target-state Review to InProgress should use audited reopen semantics");
            const auto persisted_review_reopen = store.read(*review_fixture.file_path);
            expect(persisted_review_reopen.state == ItemState::InProgress,
                "target-state reopen should persist InProgress");
            expect(persisted_review_reopen.worklog.size() >= 2 &&
                    persisted_review_reopen.worklog[persisted_review_reopen.worklog.size() - 2].find("Existing review evidence") != std::string::npos,
                "target-state reopen should preserve prior review evidence");
            expect(persisted_review_reopen.worklog.back().find("[agent=opencode]") != std::string::npos &&
                    persisted_review_reopen.worklog.back().find("State: Review -> InProgress: Acceptance criteria remain unmet.") != std::string::npos,
                "target-state reopen should append actor and rationale evidence");
            expect(persisted_review_reopen.worklog.back().find("[Ready gate validated]") != std::string::npos,
                "target-state reopen should record Ready validation evidence");

            auto incomplete_review_fixture = store.create(
                "TST", ItemType::Task, "Incomplete audited target-state reopen fixture", 955);
            incomplete_review_fixture.state = ItemState::Review;
            store.write(incomplete_review_fixture);
            index.index_item(incomplete_review_fixture);
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::update_state(
                        index,
                        root,
                        incomplete_review_fixture.id,
                        ItemState::InProgress,
                        "opencode",
                        std::string("Acceptance criteria remain unmet."));
                },
                "is not Ready",
                "target-state reopen should preserve update-state Ready validation");
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::update_state(
                        index,
                        root,
                        incomplete_review_fixture.id,
                        ItemState::InProgress,
                        "opencode",
                        std::nullopt,
                        std::nullopt,
                        true);
                },
                "rationale",
                "force may bypass Ready validation but must not bypass reopen rationale validation");
            const auto forced_incomplete_reopen = WorkitemOps::update_state(
                index,
                root,
                incomplete_review_fixture.id,
                ItemState::InProgress,
                "opencode",
                std::string("Explicit audited reopen despite incomplete Ready fields."),
                std::nullopt,
                true);
            expect(forced_incomplete_reopen.worklog_appended &&
                    store.read(*incomplete_review_fixture.file_path).state == ItemState::InProgress,
                "force with complete reopen audit evidence should retain the existing Ready bypass contract");
            expect(store.read(*incomplete_review_fixture.file_path).worklog.back().find(
                    "[Ready gate bypassed via --force]") != std::string::npos,
                "forced target-state reopen should record Ready bypass evidence");

            auto done_fixture = store.create("TST", ItemType::Task, "Done target-state reopen rejection fixture", 956);
            set_ready_fields(done_fixture);
            done_fixture.state = ItemState::Done;
            store.write(done_fixture);
            index.index_item(done_fixture);
            expect_throws_contains(
                [&]() {
                    (void)WorkitemOps::update_state(
                        index,
                        root,
                        done_fixture.id,
                        ItemState::InProgress,
                        "opencode",
                        std::string("Do not reopen Done."),
                        std::nullopt,
                        true);
                },
                "Invalid transition",
                "Done to InProgress should remain blocked even with force");
            expect(store.read(*done_fixture.file_path).state == ItemState::Done,
                "rejected Done to InProgress should not mutate state");
        }

        std::filesystem::remove_all(external_root);
        std::cout << "workitem_ops_smoke_test: PASS\n";
        std::filesystem::remove_all(root);
        return 0;
    } catch (const std::exception& ex) {
        if (!root.empty()) {
            std::error_code cleanup_error;
            std::filesystem::remove_all(root, cleanup_error);
        }
        if (!external_root.empty()) {
            std::error_code cleanup_error;
            std::filesystem::remove_all(external_root, cleanup_error);
        }
        std::cerr << "workitem_ops_smoke_test: FAIL: " << ex.what() << '\n';
        return 1;
    }
}
