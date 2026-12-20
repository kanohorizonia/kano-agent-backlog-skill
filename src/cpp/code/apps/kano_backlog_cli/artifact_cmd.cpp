#include "artifact_cmd.hpp"

#include "kano/backlog_core/config/config.hpp"
#include "kano/backlog_ops/artifact/artifact_ops.hpp"

#include <CLI/CLI.hpp>
#include <json/json.h>
#include <iostream>
#include <memory>

namespace kano::backlog_cli {
namespace {
namespace artifacts = backlog_ops::artifact;
namespace fs = std::filesystem;

struct Options {
    artifacts::Request request;
    std::string root, workspace, format = "json";
};

Json::Value dispatch(const Options& options, const std::string& path, const std::string& product,
                     const std::string& sandbox) {
    auto r = options.request;
    if (product.empty() || options.format != "json" || (!sandbox.empty() && !options.root.empty()))
        return artifacts::error(r.operation, "invalid_argument",
            "Select --product, JSON format and at most one explicit root or sandbox.");
    try {
        if (options.root.empty()) {
            const auto ctx = backlog_core::BacklogContext::resolve(path, product,
                sandbox.empty() ? std::nullopt : std::optional<std::string>(sandbox));
            r.product = ctx.product_name;
            r.product_root = ctx.product_root;
        } else {
            // A provider's explicit root is a boundary. Never redirect an
            // isolated fixture to a registry discovered in an ancestor.
            const fs::path root(options.root);
            for (const auto& part : root)
                if (part == "..") return artifacts::error(r.operation, "unsafe_path",
                    "Backlog root may not traverse parent directories.");
            r.product = product;
            r.product_root = fs::absolute(root) / "products" / product;
        }
        r.workspace = options.workspace;
    } catch (const std::exception&) {
        return artifacts::error(r.operation, "product_not_found", "Unable to resolve the selected product.");
    }
    return artifacts::execute(r);
}
} // namespace

int artifact_usage_error() {
    std::cout << artifacts::encode(artifacts::error("artifact", "invalid_argument",
        "Invalid artifact command or options. See artifact --help.")) << '\n';
    return 2;
}

CLI::App* register_artifact_commands(CLI::App& app, const std::string& path,
    const std::string& product, const std::string& sandbox, int& exit_code) {
    auto* group = app.add_subcommand("artifact", "Discover, verify and retain controlled artifacts (JSON v1)");
    group->require_subcommand(1, 1);
    const auto subgroup = [group](const char* name, const char* help) {
        auto* sub = group->add_subcommand(name, help);
        sub->require_subcommand(1, 1);
        return sub;
    };
    // Each callback owns its option bindings through CLI11 parsing and dispatch.
    const auto add = [&](CLI::App* parent, const std::string& name, const char* help) {
        auto* cmd = parent->add_subcommand(name, help);
        auto options = std::make_shared<Options>();
        auto& r = options->request;
        r.operation = parent == group ? name : parent->get_name() + "." + name;
        const bool publish = name == "publish" || name == "register";
        const bool find = name == "list" || name == "search" || name == "resolve";
        const bool retention = parent->get_name() == "retention";
        const bool policy = parent->get_name() == "policy";
        cmd->add_option("--backlog-root", options->root, "Trusted shared root containing products/<product>");
        cmd->add_option("--format", options->format, "Output format (json)");
        if (!find && name != "status" && name != "show" && name != "materialize" && name != "plan")
            cmd->add_option("--agent", r.agent, "Mutation agent")->required();
        if (!publish && !policy)
            cmd->add_option("--artifact-id", r.artifact_id, "Exact immutable ID")->required(!find && !retention);
        if (publish || find || retention || policy)
            cmd->add_option("--family", r.family, "Logical family")->required(!find);
        if (publish || find) {
            cmd->add_option("--item-id", r.item_id, publish ? "Owner display ID" : "Owner display ID or UID")->required(publish);
            cmd->add_option("--artifact-version", r.version, "Explicit version label")->required(publish);
            cmd->add_option("--kind", r.kind, "Artifact kind")->required(publish);
        }
        if (find || name == "publish")
            cmd->add_option("--filename", r.filename, "Original name or inbox basename")->required(name == "publish");
        if (find) {
            cmd->add_option("--channel", r.channel, "candidate or accepted");
            if (name != "resolve") {
                cmd->add_option("--limit", r.limit, "Page size (1-200)");
                cmd->add_option("--before-sequence", r.before_sequence, "Exclusive cursor");
            }
            if (name == "search") cmd->add_option("--query", r.query, "Space-separated metadata terms");
        }
        if (name == "register") cmd->add_option("--blob-id", r.blob_id, "Existing KOA controlled ID")->required();
        if (name == "publish") {
            cmd->add_option("--media-type", r.media_type, "Inbox file MIME type")->required();
            cmd->add_option("--inbox-name", r.inbox_name, "Reusable staging basename (defaults to --filename)");
        }
        if (publish) cmd->add_option("--entry", r.entry, "Exact single HTML member of a controlled ZIP");
        if (publish || policy)
            cmd->add_option("--keep-last", r.keep_last, "Rolling unprotected candidate count (default 3)")
                ->check(CLI::Range(1, 1000))->required(policy);
        if (!retention && !policy && name != "list" && name != "search") {
            cmd->add_option("--expected-sha256", r.expected_sha256, "Expected stored payload SHA-256")
                ->required(name == "materialize");
            cmd->add_option("--expected-materialized-sha256", r.expected_materialized_sha256,
                            "Expected named content SHA-256");
        }
        if (name == "materialize")
            cmd->add_option("--workspace", options->workspace, "Existing trusted output directory")->required();
        if (name == "pin" || name == "unpin" || parent->get_name() == "reference")
            cmd->add_option("--reference", r.reference, "Named pin or durable dependency")->required();
        if (name == "acquire") {
            cmd->add_option("--holder", r.holder, "Active work identity")->required();
            cmd->add_option("--ttl-seconds", r.ttl_seconds, "Lease duration (1-86400)")->required();
        }
        if (name == "release") cmd->add_option("--lease-id", r.lease_id, "Lease to release")->required();
        if (name == "apply") {
            cmd->add_option("--plan-hash", r.plan_hash, "Reviewed retention plan SHA-256");
            cmd->add_flag("--confirm", r.confirm, "Approve this exact plan");
        }
        cmd->callback([options, &path, &product, &sandbox, &exit_code] {
            const auto result = dispatch(*options, path, product, sandbox);
            std::cout << artifacts::encode(result) << '\n';
            exit_code = result["ok"].asBool() ? 0 : 1;
        });
    };
    add(group, "list", "List live records in publication order");
    add(group, "search", "Search metadata without reading payloads or worklogs");
    add(group, "show", "Show an exact record and protections");
    add(group, "status", "Report local presence, remote availability and Git publication separately");
    add(group, "resolve", "Resolve a version, latest candidate or explicitly accepted baseline");
    add(group, "register", "Verify and index an existing controlled blob in place");
    add(group, "publish", "Publish a local candidate from the product artifact inbox");
    add(group, "materialize", "Verify and restore the named file without overwriting");
    add(group, "promote", "Accept an exact baseline");
    add(group, "pin", "Protect an exact artifact");
    add(group, "unpin", "Remove one named pin");
    auto* refs = subgroup("reference", "Manage explicit durable dependencies");
    add(refs, "add", "Record a dependency");
    add(refs, "remove", "Release a dependency");
    auto* leases = subgroup("lease", "Protect in-flight work");
    add(leases, "acquire", "Acquire an expiring lease");
    add(leases, "release", "Release an exact lease");
    add(subgroup("policy", "Manage per-family retention"), "set", "Set the rolling window");
    auto* retention = subgroup("retention", "Review and apply exact-ID cleanup");
    add(retention, "plan", "Preview eligibility and protection reasons");
    add(retention, "apply", "Revalidate and apply an approved plan");
    return group;
}

} // namespace kano::backlog_cli
