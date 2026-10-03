#pragma once

#include "kano/backlog_core/models/models.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <vector>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace kano::backlog_core {

struct ItemIdLookupDiagnostics {
    std::size_t item_files_scanned = 0;
    std::size_t candidate_files_read = 0;
    std::size_t matches = 0;
    bool canonical_filename_filter = true;
};

struct CanonicalWriteRevision {
    std::string current;
    std::optional<std::string> previous;
    std::string operation = "unbound";
    std::optional<std::string> source_ref_hash;
    std::uint64_t content_size = 0;
    std::optional<std::string> content_hash;
};

class CanonicalStore {
public:
    using WriteGuard = std::function<bool(std::string_view)>;

    explicit CanonicalStore(const std::filesystem::path& product_root);

    /**
     * Read and parse a markdown backlog item from file.
     * Throws ItemNotFoundError or ParseError.
     */
    BacklogItem read(const std::filesystem::path& item_path) const;

    /**
     * Read one bounded binary buffer and parse the item from those exact bytes.
     * Throws ItemNotFoundError or ParseError.
     */
    std::pair<BacklogItem, std::string> read_with_bytes(const std::filesystem::path& item_path) const;

    /**
     * Read only frontmatter-backed metadata from a markdown backlog item.
     * Body sections are intentionally skipped for metadata-only scans.
     */
    BacklogItem read_metadata(const std::filesystem::path& item_path) const;

    /** Parse bounded Git blob metadata with the same identity parser as files. */
    static BacklogItem parse_metadata(
        const std::filesystem::path& item_path,
        std::string_view content,
        std::size_t maximum_bytes
    );

    /**
     * Read frontmatter-backed metadata without retaining bytes beyond the supplied cap.
     * Body sections are intentionally skipped and bytes_read reports bounded file input.
     */
    BacklogItem read_metadata_bounded(
        const std::filesystem::path& item_path,
        std::size_t maximum_bytes,
        std::size_t* bytes_read = nullptr
    ) const;

    /**
     * Write item to file, preserving frontmatter and body structure.
     * Throws ValidationError or WriteError.
     */
    void write(BacklogItem& item, const WriteGuard& guard = {}) const;

    CanonicalWriteRevision write_materialized(
        const std::filesystem::path& item_path,
        std::string_view content,
        const WriteGuard& guard = {}
    ) const;

    CanonicalWriteRevision write_new_materialized(
        const std::filesystem::path& item_path,
        std::string_view content
    ) const;

    CanonicalWriteRevision remove_file(const std::filesystem::path& item_path) const;

    CanonicalWriteRevision move_file(
        const std::filesystem::path& source_path,
        const std::filesystem::path& destination_path
    ) const;

    CanonicalWriteRevision read_write_revision() const;

    CanonicalWriteRevision begin_write() const;

    CanonicalWriteRevision reset_write_revision() const;

    /**
     * Create a new item with auto-generated ID, UID, and file path.
     * Does NOT write to disk yet.
     */
    BacklogItem create(
        const std::string& prefix,
        ItemType type, 
        const std::string& title, 
        int next_number,
        const std::optional<std::string>& parent = std::nullopt
    ) const;

    /**
     * List all item file paths, optionally filtered by type.
     */
    std::vector<std::filesystem::path> list_items(std::optional<ItemType> type = std::nullopt) const;

    /**
     * Resolve the deterministic path bucket for a display id when possible.
     * Returns nullopt for unsupported ids, missing files, or ambiguous matches.
     */
    std::optional<std::filesystem::path> find_item_path_by_id(const std::string& id) const;

    /**
     * Find every canonical active item whose filename and frontmatter match the display id.
     * Canonical filenames are scanned across the entire product, including unexpected
     * type/bucket locations, while unrelated frontmatter files are not opened.
     */
    std::vector<std::filesystem::path> find_item_paths_by_id(
        const std::string& id,
        ItemIdLookupDiagnostics* diagnostics = nullptr
    ) const;

    // Helpers
    int get_next_id_number(ItemType type) const;
    int get_max_id_number(const std::string& prefix, ItemType type) const;
    static std::string slugify(const std::string& text);
    static std::string generate_uuid_v7();

private:
    CanonicalWriteRevision persist_materialized(
        const std::filesystem::path& item_path,
        std::string_view content,
        const WriteGuard& guard,
        bool create_new
    ) const;

    std::filesystem::path product_root_;
    std::filesystem::path items_root_;
};

} // namespace kano::backlog_core
