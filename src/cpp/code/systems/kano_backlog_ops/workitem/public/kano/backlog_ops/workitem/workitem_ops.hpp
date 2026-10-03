#pragma once

#include "kano/backlog_core/models/models.hpp"
#include "kano/backlog_ops/index/backlog_index.hpp"
#include <string>
#include <vector>
#include <optional>
#include <filesystem>

namespace kano::backlog_ops {

struct IntentStackEntry {
    kano::backlog_core::BacklogItem item;
    std::string role;
    int depth = 0;
};

struct IntentStackResult {
    std::vector<IntentStackEntry> chain;
    std::vector<std::string> warnings;
    std::vector<std::string> evidence_refs;
};

struct WorkOrderAdmissionCandidateChild {
    std::string id;
    std::string type;
    std::string state;
    std::string title;
    std::string work_intent;
    std::string recommendation;
};

struct WorkOrderAdmissionResult {
    std::string item_id;
    std::string item_type;
    std::string requested_intent;
    std::string effective_intent;
    bool admitted = false;
    std::string reason_code;
    std::string message;
    bool requires_explicit_intent = false;
    bool would_create_work_order = false;
    bool would_dispatch = false;
    bool starts_agent = false;
    bool dispatches_work = false;
    std::vector<WorkOrderAdmissionCandidateChild> candidate_children;
};

struct DuplicateAdmissionEvidence {
    std::string search_query;
    std::string search_scope;
    std::vector<std::string> candidates;
    std::vector<std::string> candidates_read;
    std::string decision;
    std::string rationale;
    bool override_requested = false;
};

struct IncomingIdentityOptions {
    std::filesystem::path backlog_root;
    std::string incoming_ref;
    std::string single_product;
    std::size_t max_items = 16384; // per side
    std::size_t max_tree_entries = 65536;
    std::size_t max_item_bytes = 1024 * 1024;
    std::size_t max_total_bytes = 64 * 1024 * 1024;
    int timeout_ms = 30000; // aggregate inspection deadline
};

struct IncomingItemIdentity {
    std::string side;
    std::string id;
    std::string uid;
    std::string product;
    std::string path; // repository-relative, also for uncommitted canonical items
};

struct IncomingIdentityCollision {
    std::string id;
    std::vector<IncomingItemIdentity> identities;
};

struct IncomingIdentityReport {
    std::string incoming_ref;
    std::string incoming_tree;
    std::size_t current_items = 0;
    std::size_t incoming_items = 0;
    std::size_t same_uid_pairs = 0; // ordinary content/path drift is allowed
    std::vector<IncomingIdentityCollision> collisions;
    bool admitted() const { return collisions.empty(); }
    std::string to_json() const;
};

class WorkitemOps {
public:
    /** Read-only convergence admission. Never opens an index or allocates IDs. */
    static IncomingIdentityReport inspect_incoming_identities(const IncomingIdentityOptions& options);

    /**
     * Create a new backlog item.
     */
    static kano::backlog_core::CreateItemResult create_item(
        BacklogIndex& index,
        const std::filesystem::path& backlog_root,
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
        std::string reviewer_source = "",
        DuplicateAdmissionEvidence duplicate_admission = {},
        std::optional<std::string> idempotency_key = std::nullopt,
        std::optional<std::string> request_context_sha256 = std::nullopt
    );

    /**
     * Update item state with transition validation.
     */
    static kano::backlog_core::UpdateStateResult update_state(
        BacklogIndex& index,
        const std::filesystem::path& backlog_root,
        const std::string& item_ref,
        kano::backlog_core::ItemState new_state,
        const std::string& agent,
        std::optional<std::string> message = std::nullopt,
        std::optional<std::string> duplicate_of = std::nullopt,
        bool force = false,
        bool sync_parent = true
    );

    /**
     * Apply a raw state action while enforcing operation-level admission rules.
     */
    static kano::backlog_core::BacklogItem transition_state_action(
        const std::filesystem::path& backlog_root,
        const std::string& item_ref,
        kano::backlog_core::StateAction action,
        std::optional<std::string> agent = std::nullopt,
        std::optional<std::string> message = std::nullopt,
        std::optional<std::string> model = std::nullopt,
        BacklogIndex* index = nullptr
    );

    /**
     * Change parent of an item.
     */
    static void remap_parent(
        BacklogIndex& index,
        const std::filesystem::path& backlog_root,
        const std::string& item_ref,
        const std::string& new_parent_ref,
        const std::string& agent
    );

    /**
     * Trash an item by moving it to the _trash repository.
     */
    static kano::backlog_core::TrashItemResult trash_item(
        BacklogIndex& index,
        const std::filesystem::path& backlog_root,
        const std::string& item_ref,
        const std::string& agent,
        std::optional<std::string> reason = std::nullopt
    );

    /**
     * Record a decision in a work item's frontmatter and body.
     */
    static kano::backlog_core::DecisionWritebackResult add_decision_writeback(
        BacklogIndex& index,
        const std::filesystem::path& backlog_root,
        const std::string& item_ref,
        const std::string& decision,
        const std::string& agent,
        std::optional<std::string> source = std::nullopt
    );

    /**
     * Remap an item's ID (rename file and update references).
     */
    static kano::backlog_core::RemapIdResult remap_id(
        BacklogIndex& index,
        const std::filesystem::path& backlog_root,
        const std::string& item_ref,
        const std::string& new_id,
        const std::string& agent
    );

    /**
     * Resolve a read-only current-item-to-parent intent stack.
     */
    static IntentStackResult resolve_intent_stack(
        const std::filesystem::path& backlog_root,
        const std::string& item_ref,
        int max_depth = 8
    );

    /**
     * Evaluate read-only work-order admission policy for an item.
     */
    static WorkOrderAdmissionResult evaluate_work_order_admission(
        const std::filesystem::path& backlog_root,
        const std::string& item_ref,
        std::optional<std::string> requested_intent = std::nullopt,
        bool source_changing_hint = false
    );
};

} // namespace kano::backlog_ops
