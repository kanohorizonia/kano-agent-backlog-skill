#include "kano/backlog_ops/workitem/workitem_ops.hpp"
#include "kano/backlog_core/diagnostics/mutation_timing.hpp"
#include "kano/backlog_core/frontmatter/canonical_store.hpp"
#include "kano/backlog_core/refs/ref_resolver.hpp"
#include "kano/backlog_core/refs/ref_parser.hpp"
#include <kano_process.h>
#include "kano/backlog_core/state/state_machine.hpp"
#include "kano/backlog_core/validation/validator.hpp"
#include "kano/backlog_ops/templates/template_ops.hpp"
#include <algorithm>
#include <atomic>
#include <fstream>
#include <future>
#include <iomanip>
#include <chrono>
#include <ctime>
#include <sstream>
#include <cctype>
#include <cstdlib>
#include <set>
#include <array>
#include <cerrno>
#include <cstdint>
#include <string_view>
#include <thread>
#include <json/json.h>
#include <limits>
#include <iterator>
#include <map>
#include <memory>
#include <tuple>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/magic.h>
#include <sys/vfs.h>
#elif defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/mount.h>
#endif
#endif

namespace kano::backlog_ops {

using namespace kano::backlog_core;

namespace {

// The common-dir reservation record survives a crash. This process lock only
// serializes active creators; the OS releases it on process termination.
class CreateRequestLock {
public:
    explicit CreateRequestLock(const std::filesystem::path& path) {
        std::filesystem::create_directories(path.parent_path());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
#ifdef _WIN32
        while (handle_ == INVALID_HANDLE_VALUE) {
            handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) {
                break;
            }
            const auto error = GetLastError();
            if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) {
                throw std::runtime_error("item_create.request_lock_failed");
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("item_create.active_writer_timeout");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
#else
        descriptor_ = ::open(path.c_str(), O_CREAT | O_RDWR, 0600);
        if (descriptor_ < 0) {
            throw std::runtime_error("item_create.request_lock_failed");
        }
        while (::flock(descriptor_, LOCK_EX | LOCK_NB) != 0) {
            if (errno != EWOULDBLOCK && errno != EAGAIN) {
                ::close(descriptor_);
                descriptor_ = -1;
                throw std::runtime_error("item_create.request_lock_failed");
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                ::close(descriptor_);
                descriptor_ = -1;
                throw std::runtime_error("item_create.active_writer_timeout");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
#endif
    }

    ~CreateRequestLock() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
#else
        if (descriptor_ >= 0) {
            ::flock(descriptor_, LOCK_UN);
            ::close(descriptor_);
        }
#endif
    }

    CreateRequestLock(const CreateRequestLock&) = delete;
    CreateRequestLock& operator=(const CreateRequestLock&) = delete;

private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int descriptor_ = -1;
#endif
};

std::string trim_text(std::string value);

BacklogItem resolve_item_or_throw(
    const CanonicalStore& store,
    const std::filesystem::path& root,
    const std::string& item_ref,
    BacklogIndex* index
) {
    if (index) {
        if (auto item = index->read_item_for_mutation(root, item_ref)) {
            return *std::move(item);
        }
    }
    RefResolver resolver(store);
    return resolver.resolve(item_ref);
}

std::filesystem::path normalize_path(const std::filesystem::path& path) {
    std::error_code ec;
    auto normalized = std::filesystem::weakly_canonical(path, ec);
    if (!ec) {
        return normalized.lexically_normal();
    }

    auto absolute = std::filesystem::absolute(path, ec);
    if (!ec) {
        return absolute.lexically_normal();
    }

    return path.lexically_normal();
}

std::optional<std::string> read_first_line(const std::filesystem::path& path) {
    std::ifstream input(path);
    std::string line;
    if (!input.is_open() || !std::getline(input, line)) {
        return std::nullopt;
    }
    return trim_text(line);
}

// On a non-Windows route, a linked worktree whose gitdir holds a well-formed host
// Windows path (drive "C:\..." or UNC "\\host\...") belongs to the host, not this
// container. When no bind-mount mapping is configured (KOB_WORKTREE_WINDOWS_PATH_MAP_FILE
// unset) it cannot be verified here; the caller verifies only the canonical main
// worktree scope instead of failing closed. A malformed or mapped pointer returns
// false so the existing fail-closed verification still applies.
bool foreign_host_worktree(const std::filesystem::path& gitdir_file) {
#ifndef _WIN32
    if (std::getenv("KOB_WORKTREE_WINDOWS_PATH_MAP_FILE") != nullptr) {
        return false;
    }
    const auto line = read_first_line(gitdir_file);
    if (!line) {
        return false;
    }
    const std::string& text = *line;
    const auto is_drive_letter = [](char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
    };
    if (text.size() >= 3 && is_drive_letter(text[0]) && text[1] == ':' &&
        (text[2] == '\\' || text[2] == '/')) {
        return true;
    }
    return text.starts_with("\\\\") || text.starts_with("//");
#else
    (void)gitdir_file;
    return false;
#endif
}

struct SharedIdReservationContext {
    std::filesystem::path git_dir;
    std::filesystem::path git_common_dir;
    std::filesystem::path repository_root;
    std::filesystem::path product_relative_path;
};

[[noreturn]] void unverified_worktree_registry() {
    throw std::runtime_error(
        "item_create.worktree_registry_incomplete: cannot verify the registered Git worktree scope "
        "on this storage route; no new item ID reserved");
}

std::filesystem::file_status worktree_status(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        unverified_worktree_registry();
    }
    return status;
}

class WindowsWorktreePathMap {
#if defined(__linux__)
public:
    std::filesystem::path translate(const std::string& text) {
        const auto path = windows_drive_path(text);
        const auto folded = fold_ascii_case(path);
        if (!mounts_) {
            mounts_ = read_mounts();
        }
        const Mounts::value_type* best = nullptr;
        for (const auto& mount : *mounts_) {
            const auto& source = mount.first;
            if ((folded == source ||
                    (folded.starts_with(source) && folded[source.size()] == '/')) &&
                (!best || source.size() > best->first.size())) {
                best = &mount;
            }
        }
        if (!best) {
            unverified_worktree_registry();
        }

        auto target = best->second;
        if (path.size() > best->first.size()) {
            target /= path.substr(best->first.size() + 1);
        }
        std::error_code error;
        // All translated entries need positive filesystem evidence. In
        // particular, absence on this route never proves host abandonment.
        const auto resolved = std::filesystem::canonical(target, error);
        if (error || resolved != target) {
            unverified_worktree_registry();
        }
        return target;
    }

private:
    using Mounts = std::map<std::string, std::filesystem::path>;

    static std::string fold_ascii_case(std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
            return static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
        });
        return text;
    }

    static std::string windows_drive_path(std::string text) {
        std::replace(text.begin(), text.end(), '\\', '/');
        const auto is_drive_letter = [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        };
        if (text.size() < 4 || !is_drive_letter(text[0]) ||
            text[1] != ':' || text[2] != '/' || text.find("//") != std::string::npos ||
            text.find_first_of(":\"<>|?*", 3) != std::string::npos ||
            std::any_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20; })) {
            unverified_worktree_registry();
        }
        for (const auto& component : std::filesystem::path(text.substr(3))) {
            const auto name = component.string();
            // Windows aliases components with trailing dots or spaces.
            if (name.empty() || name.back() == '.' || name.back() == ' ') {
                unverified_worktree_registry();
            }
        }
        return text;
    }

    static Mounts read_mounts() {
        const auto* value = std::getenv("KOB_WORKTREE_WINDOWS_PATH_MAP_FILE");
        if (!value) {
            unverified_worktree_registry();
        }
        const std::filesystem::path file(value);
        if (!file.is_absolute() || !std::filesystem::is_regular_file(worktree_status(file))) {
            unverified_worktree_registry();
        }
        constexpr std::size_t max_bytes = 64 * 1024;
        std::ifstream input(file, std::ios::binary);
        std::string content(max_bytes + 1, '\0');
        input.read(content.data(), static_cast<std::streamsize>(content.size()));
        if (!input.eof() || input.bad()) {
            unverified_worktree_registry();
        }
        content.resize(static_cast<std::size_t>(input.gcount()));

        Json::CharReaderBuilder builder;
        Json::CharReaderBuilder::strictMode(&builder.settings_);
        const std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        Json::Value mappings;
        if (!reader->parse(content.data(), content.data() + content.size(), &mappings, nullptr) ||
            !mappings.isObject()) {
            unverified_worktree_registry();
        }

        Mounts result;
        for (const auto& source : mappings.getMemberNames()) {
            if (!mappings[source].isString()) {
                unverified_worktree_registry();
            }
            const auto destination = mappings[source].asString();
            const std::filesystem::path target(destination);
            if (destination.find('\0') != std::string::npos || !target.is_absolute() ||
                destination.starts_with("//") || target == target.root_path() ||
                target != target.lexically_normal() ||
                !result.emplace(fold_ascii_case(windows_drive_path(source)), target).second) {
                unverified_worktree_registry();
            }
        }
        return result;
    }

    std::optional<Mounts> mounts_;
#endif
};

struct WorktreePointer {
    std::filesystem::path target;
    bool translated = false;
};

WorktreePointer read_worktree_pointer(
    const std::filesystem::path& file,
    const std::string_view prefix = {},
    [[maybe_unused]] WindowsWorktreePathMap* windows_map = nullptr
) {
    if (!std::filesystem::is_regular_file(worktree_status(file))) {
        unverified_worktree_registry();
    }
    const auto line = read_first_line(file);
    if (!line || !line->starts_with(prefix)) {
        unverified_worktree_registry();
    }
    const auto text = trim_text(line->substr(prefix.size()));
#ifndef _WIN32
    if (text.size() >= 2 && std::isalpha(static_cast<unsigned char>(text[0])) && text[1] == ':') {
#if defined(__linux__)
        if (windows_map) {
            return {windows_map->translate(text), true};
        }
#endif
        unverified_worktree_registry();
    }
    if (text.starts_with("\\") || text.starts_with("//")) {
        unverified_worktree_registry();
    }
#endif
    const std::filesystem::path target(text);
    if (text.empty() || text.find('\0') != std::string::npos ||
        (target.has_root_path() && !target.is_absolute())) {
        unverified_worktree_registry();
    }
    return {file.parent_path() / target};
}

std::filesystem::path canonical_worktree_directory(const std::filesystem::path& directory) {
    std::error_code error;
    const auto resolved = std::filesystem::canonical(directory, error);
    if (error || !std::filesystem::is_directory(worktree_status(resolved))) {
        unverified_worktree_registry();
    }
    return resolved;
}

bool local_worktree_volume(
    const std::filesystem::path& directory,
    const std::filesystem::path& common_git_dir
) {
#ifdef _WIN32
    (void)common_git_dir;
    std::wstring mount(32768, L'\0');
    return GetVolumePathNameW(directory.c_str(), mount.data(), static_cast<DWORD>(mount.size())) &&
        GetDriveTypeW(mount.c_str()) == DRIVE_FIXED;
#else
    struct stat parent{};
    struct stat registry{};
    if (::stat(directory.c_str(), &parent) != 0 || ::stat(common_git_dir.c_str(), &registry) != 0 ||
        parent.st_dev != registry.st_dev) {
        return false;
    }
#if defined(__linux__)
    struct statfs volume{};
    return ::statfs(directory.c_str(), &volume) == 0 &&
        (volume.f_type == EXT4_SUPER_MAGIC || volume.f_type == XFS_SUPER_MAGIC ||
            volume.f_type == BTRFS_SUPER_MAGIC || volume.f_type == TMPFS_MAGIC ||
            volume.f_type == OVERLAYFS_SUPER_MAGIC);
#elif defined(__APPLE__) || defined(__FreeBSD__)
    struct statfs volume{};
    return ::statfs(directory.c_str(), &volume) == 0 && (volume.f_flags & MNT_LOCAL) != 0;
#else
    return false;
#endif
#endif
}

bool missing_native_worktree(
    const std::filesystem::path& checkout,
    const std::filesystem::path& common_git_dir
) {
    auto visible = checkout.root_path();
    if (!std::filesystem::is_directory(worktree_status(visible))) {
        return false;
    }
    const auto components = checkout.relative_path();
    for (auto component = components.begin(); component != components.end(); ++component) {
        if (*component == ".") {
            continue;
        }
        if (*component == "..") {
            visible = visible.parent_path();
            continue;
        }
        const auto next = visible / *component;
        const auto status = worktree_status(next);
        if (status.type() == std::filesystem::file_type::not_found) {
            return std::find(std::next(component), components.end(), "..") == components.end() &&
                local_worktree_volume(visible, common_git_dir);
        }
        if (!std::filesystem::is_directory(status)) {
            return false;
        }
#ifdef _WIN32
        const auto attributes = GetFileAttributesW(next.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return false;
        }
#endif
        visible = next;
    }
    return false;
}

std::optional<SharedIdReservationContext> find_shared_id_reservation_context(
    const std::filesystem::path& backlog_root
) {
    auto cursor = normalize_path(backlog_root);
    while (!cursor.empty()) {
        const auto dot_git = cursor / ".git";
        const auto status = worktree_status(dot_git);
        std::filesystem::path git_dir;
        if (std::filesystem::is_directory(status)) {
            git_dir = canonical_worktree_directory(dot_git);
        } else if (std::filesystem::is_regular_file(status)) {
            git_dir = canonical_worktree_directory(read_worktree_pointer(dot_git, "gitdir:").target);
        } else if (status.type() != std::filesystem::file_type::not_found) {
            unverified_worktree_registry();
        }

        if (!git_dir.empty()) {
            auto common_dir = git_dir;
            const auto common_pointer = git_dir / "commondir";
            if (std::filesystem::exists(worktree_status(common_pointer))) {
                common_dir = canonical_worktree_directory(read_worktree_pointer(common_pointer).target);
            }
            std::error_code relative_error;
            auto product_relative = std::filesystem::relative(normalize_path(backlog_root), cursor, relative_error);
            if (relative_error || product_relative.empty() || product_relative.has_root_path() ||
                std::find(product_relative.begin(), product_relative.end(), "..") != product_relative.end()) {
                unverified_worktree_registry();
            }
            return SharedIdReservationContext{git_dir, common_dir, cursor, product_relative};
        }

        const auto parent = cursor.parent_path();
        if (parent == cursor) {
            break;
        }
        cursor = parent;
    }
    return std::nullopt;
}

std::vector<std::filesystem::path> registered_product_roots(const SharedIdReservationContext& context) {
    std::set<std::filesystem::path> roots{normalize_path(context.repository_root / context.product_relative_path)};
    const auto worktrees_dir = context.git_common_dir / "worktrees";
    WindowsWorktreePathMap windows_map;
    const auto add_product = [&](const std::filesystem::path& checkout) {
        auto product = checkout;
        for (const auto& component : context.product_relative_path) {
            if (component == ".") {
                continue;
            }
            product /= component;
            const auto status = worktree_status(product);
            if (status.type() == std::filesystem::file_type::not_found) {
                return;
            }
            if (!std::filesystem::is_directory(status)) {
                unverified_worktree_registry();
            }
        }
        roots.insert(product);
    };
    const bool active_linked = context.git_dir != context.git_common_dir;
    if (active_linked) {
        // This layout gives the primary checkout a physical .git directory.
        if (context.git_dir.parent_path() != worktrees_dir ||
            context.git_common_dir.filename() != ".git") {
            unverified_worktree_registry();
        }
        add_product(context.git_common_dir.parent_path());
    }
    bool active_verified = !active_linked;
    const auto registry_status = worktree_status(worktrees_dir);
    if (std::filesystem::is_directory(registry_status)) {
        std::error_code error;
        std::filesystem::directory_iterator entry(worktrees_dir, error);
        const std::filesystem::directory_iterator end;
        for (; !error && entry != end; entry.increment(error)) {
            const auto entry_status = entry->symlink_status(error);
            if (!std::filesystem::is_directory(entry_status)) {
                if (error || !std::filesystem::is_regular_file(entry_status)) {
                    unverified_worktree_registry();
                }
                continue;
            }
            const auto git_dir = entry->path();
            // KOA-BUG-0206: a linked worktree whose gitdir holds an unmapped host
            // Windows path lives on the host, not this container route. Skip it and
            // verify only the canonical main worktree scope instead of failing.
            if (foreign_host_worktree(git_dir / "gitdir")) {
                continue;
            }
            const auto forward = read_worktree_pointer(git_dir / "gitdir", {}, &windows_map);
            const auto& marker = forward.target;
            const auto checkout = marker.parent_path();
            if (marker.filename() != ".git") {
                unverified_worktree_registry();
            }
            const auto marker_status = worktree_status(marker);
            if (!forward.translated && marker_status.type() == std::filesystem::file_type::not_found &&
                worktree_status(git_dir / "locked").type() == std::filesystem::file_type::not_found &&
                missing_native_worktree(checkout, context.git_common_dir)) {
                // An unlocked checkout missing on a visible local volume is prunable.
                continue;
            }
            if (!std::filesystem::is_regular_file(marker_status) ||
                canonical_worktree_directory(read_worktree_pointer(marker, "gitdir:", &windows_map).target) !=
                    git_dir ||
                canonical_worktree_directory(read_worktree_pointer(git_dir / "commondir", {}, &windows_map).target) !=
                    context.git_common_dir) {
                unverified_worktree_registry();
            }
            const auto checkout_root = canonical_worktree_directory(checkout);
            if (forward.translated && checkout_root != checkout) {
                unverified_worktree_registry();
            }
            if (git_dir == context.git_dir) {
                if (checkout_root != context.repository_root) {
                    unverified_worktree_registry();
                }
                active_verified = true;
            }
            add_product(checkout_root);
        }
        if (error) {
            unverified_worktree_registry();
        }
    } else if (registry_status.type() != std::filesystem::file_type::not_found) {
        unverified_worktree_registry();
    }
    if (!active_verified) {
        unverified_worktree_registry();
    }
    return {roots.begin(), roots.end()};
}

bool is_inside_root(const std::filesystem::path& path, const std::filesystem::path& root) {
    const auto normalized_path = normalize_path(path);
    const auto normalized_root = normalize_path(root);
    std::error_code ec;
    auto relative = std::filesystem::relative(normalized_path, normalized_root, ec);
    if (ec || relative.empty() || relative.is_absolute()) {
        return false;
    }
    for (const auto& component : relative) {
        if (component == "..") {
            return false;
        }
    }
    return true;
}

bool looks_like_path_ref(const std::string& ref) {
    return ref.find('/') != std::string::npos ||
           ref.find('\\') != std::string::npos ||
           ref.find(':') != std::string::npos;
}

std::string parent_ref_for_diagnostic(const std::string& ref) {
    if (looks_like_path_ref(ref)) {
        return "<path-like parent ref redacted>";
    }
    return ref;
}

std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string trim_text(std::string value) {
    const auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

void validate_ready_or_throw(const BacklogItem& item) {
    const auto [ready, gaps] = Validator::is_ready(item);
    if (ready) {
        return;
    }

    std::string gap_message;
    for (const auto& gap : gaps) {
        gap_message += (gap_message.empty() ? "" : ", ") + gap;
    }
    throw std::runtime_error("Item " + item.id + " is not Ready. Missing fields: " + gap_message);
}

bool text_contains_any(const std::optional<std::string>& text, const std::vector<std::string>& needles) {
    if (!text) {
        return false;
    }
    const std::string haystack = lower_copy(*text);
    return std::any_of(needles.begin(), needles.end(), [&](const std::string& needle) {
        return haystack.find(needle) != std::string::npos;
    });
}

bool worklog_contains_any(const BacklogItem& item, const std::vector<std::string>& needles) {
    return std::any_of(item.worklog.begin(), item.worklog.end(), [&](const std::string& line) {
        const std::string haystack = lower_copy(line);
        return std::any_of(needles.begin(), needles.end(), [&](const std::string& needle) {
            return haystack.find(needle) != std::string::npos;
        });
    });
}

std::vector<std::string> split_evidence_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    return lines;
}

bool has_unresolved_intent_alignment_evidence(const BacklogItem& item) {
    static constexpr std::array<std::string_view, 11> resolution_markers = {
        "intent alignment resolution:",
        "intent drift resolution:",
        "drift resolution:",
        "drift finding resolved",
        "drift resolved",
        "violation resolved",
        "no intent violation",
        "no do not violation",
        "no unresolved drift",
        "intent amendments resolved: ok",
        "warning is explicitly resolved"
    };
    static constexpr std::array<std::string_view, 2> structured_active_markers = {
        "intent drift finding:",
        "intent drift finding recorded"
    };
    static constexpr std::array<std::string_view, 5> amendment_active_markers = {
        "blocks done",
        "unresolved drift",
        "remains unresolved",
        "do not violation",
        "intent violation"
    };

    bool unresolved = false;
    const auto inspect_text = [&](const std::string& text, const bool is_intent_amendment) {
        for (const auto& evidence_line : split_evidence_lines(text)) {
            const auto line = lower_copy(evidence_line);
            const auto contains_any = [&](const auto& markers) {
                return std::any_of(markers.begin(), markers.end(), [&](std::string_view marker) {
                    return line.find(marker) != std::string::npos;
                });
            };

            // Evidence is chronological. An explicit resolution clears earlier findings,
            // including when the resolution line repeats the finding it closes.
            if (contains_any(resolution_markers)) {
                unresolved = false;
                continue;
            }
            const bool compliance_scope =
                line.find("do not compliance") != std::string::npos ||
                line.find("intent alignment") != std::string::npos;
            const bool explicit_violation_status = line.find(": violation") != std::string::npos;
            if (contains_any(structured_active_markers) || (compliance_scope && explicit_violation_status)) {
                unresolved = true;
                continue;
            }
            if (is_intent_amendment) {
                const auto trimmed = trim_text(line);
                const bool is_active_field =
                    trimmed.starts_with("reason:") || trimmed.starts_with("correction:");
                if (is_active_field && contains_any(amendment_active_markers)) {
                    unresolved = true;
                }
            }
        }
    };

    if (item.intent_amendments) {
        inspect_text(*item.intent_amendments, true);
    }
    for (const auto& entry : item.worklog) {
        inspect_text(entry, false);
    }
    return unresolved;
}

std::vector<std::string> branch_convergence_evidence_lines(const BacklogItem& item) {
    std::vector<std::string> lines;
    if (item.intent_amendments) {
        auto amendment_lines = split_evidence_lines(*item.intent_amendments);
        lines.insert(lines.end(), amendment_lines.begin(), amendment_lines.end());
    }
    lines.insert(lines.end(), item.worklog.begin(), item.worklog.end());
    return lines;
}

bool evidence_contains_any(const std::vector<std::string>& lines, const std::vector<std::string>& needles) {
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) {
        const std::string haystack = lower_copy(line);
        return std::any_of(needles.begin(), needles.end(), [&](const std::string& needle) {
            return haystack.find(needle) != std::string::npos;
        });
    });
}

std::optional<std::size_t> find_evidence_key_position(
    const std::string& lowered,
    const std::string& key_pattern
) {
    std::size_t searchBegin = 0;
    while (searchBegin < lowered.size()) {
        const auto keyPos = lowered.find(key_pattern, searchBegin);
        if (keyPos == std::string::npos) {
            return std::nullopt;
        }
        if (keyPos == 0) {
            return keyPos;
        }
        const auto preceding = static_cast<unsigned char>(lowered[keyPos - 1]);
        if (std::isspace(preceding) ||
            lowered[keyPos - 1] == ';' ||
            lowered[keyPos - 1] == ',' ||
            lowered[keyPos - 1] == ':') {
            return keyPos;
        }
        searchBegin = keyPos + 1;
    }
    return std::nullopt;
}

std::optional<std::string> extract_evidence_token(
    const std::vector<std::string>& lines,
    const std::string& key,
    bool require_branch_convergence_line = false
) {
    const std::string key_pattern = lower_copy(key) + "=";
    for (const auto& line : lines) {
        const std::string lowered = lower_copy(line);
        if (require_branch_convergence_line && lowered.find("branch convergence:") == std::string::npos) {
            continue;
        }
        const auto keyPos = find_evidence_key_position(lowered, key_pattern);
        if (!keyPos) {
            continue;
        }
        auto value_begin = *keyPos + key_pattern.size();
        while (value_begin < line.size() && std::isspace(static_cast<unsigned char>(line[value_begin]))) {
            ++value_begin;
        }
        auto value_end = value_begin;
        while (value_end < line.size()) {
            const auto ch = static_cast<unsigned char>(line[value_end]);
            if (std::isspace(ch) || line[value_end] == ';' || line[value_end] == ',') {
                break;
            }
            ++value_end;
        }
        auto value = trim_text(line.substr(value_begin, value_end - value_begin));
        if (!value.empty()) {
            return value;
        }
    }
    return std::nullopt;
}

std::optional<std::string> extract_evidence_field(const std::string& line, const std::string& key) {
    const std::string key_pattern = lower_copy(key) + "=";
    const std::string lowered = lower_copy(line);
    const auto keyPos = find_evidence_key_position(lowered, key_pattern);
    if (!keyPos) {
        return std::nullopt;
    }
    auto value_begin = *keyPos + key_pattern.size();
    while (value_begin < line.size() && std::isspace(static_cast<unsigned char>(line[value_begin]))) {
        ++value_begin;
    }
    auto value_end = line.find(';', value_begin);
    if (value_end == std::string::npos) {
        value_end = line.size();
    }
    auto value = trim_text(line.substr(value_begin, value_end - value_begin));
    if (!value.empty()) {
        return value;
    }
    return std::nullopt;
}

bool evidence_yes(const std::optional<std::string>& value) {
    if (!value) {
        return false;
    }
    const auto normalized = lower_copy(trim_text(*value));
    return normalized == "true" || normalized == "yes";
}

bool evidence_remote_published(const std::optional<std::string>& value) {
    if (!value) {
        return false;
    }
    if (evidence_yes(value)) {
        return true;
    }
    const auto normalized = lower_copy(trim_text(*value));
    if (normalized.empty() ||
        normalized.starts_with("pending") ||
        normalized == "false" ||
        normalized == "no" ||
        normalized == "none" ||
        normalized == "unknown" ||
        normalized == "unpublished" ||
        normalized == "local-only") {
        return false;
    }
    return normalized.find('/') != std::string::npos;
}

bool is_structured_branch_convergence_evidence_line(const std::string& line) {
    if (lower_copy(line).find("branch convergence:") != std::string::npos) {
        return true;
    }
    const bool hasTarget =
        extract_evidence_field(line, "target_branch").has_value() ||
        extract_evidence_field(line, "target").has_value();
    return hasTarget && extract_evidence_field(line, "implementation_commit").has_value();
}

std::vector<std::string> structured_branch_convergence_evidence_lines(
    const std::vector<std::string>& evidence
) {
    std::vector<std::string> lines;
    for (const auto& text : evidence) {
        for (const auto& line : split_evidence_lines(text)) {
            if (is_structured_branch_convergence_evidence_line(line)) {
                lines.push_back(line);
            }
        }
    }
    return lines;
}

bool is_complete_branch_convergence_line(const std::string& line) {
    if (lower_copy(line).find("branch convergence:") == std::string::npos) {
        return false;
    }
    const bool hasTarget =
        extract_evidence_field(line, "target_branch").has_value() ||
        extract_evidence_field(line, "target").has_value();
    return hasTarget &&
        extract_evidence_field(line, "implementation_commit").has_value() &&
        evidence_yes(extract_evidence_field(line, "reachable_from_target")) &&
        evidence_remote_published(extract_evidence_field(line, "remote_publication"));
}

struct BlockedConvergenceEvidence {
    bool present = false;
    std::optional<std::string> branch;
    std::optional<std::string> reason;
    std::optional<std::string> next;
    std::optional<std::string> blocker;
};

BlockedConvergenceEvidence find_blocked_convergence(const std::vector<std::string>& lines) {
    BlockedConvergenceEvidence evidence;
    for (const auto& text : lines) {
        for (const auto& line : split_evidence_lines(text)) {
            if (lower_copy(line).find("blocked convergence:") != std::string::npos) {
                evidence.present = true;
                evidence.branch = extract_evidence_field(line, "branch");
                evidence.reason = extract_evidence_field(line, "reason");
                evidence.next = extract_evidence_field(line, "next");
                evidence.blocker = extract_evidence_field(line, "blocker");
                continue;
            }
            if (evidence.present && is_complete_branch_convergence_line(line)) {
                evidence = {};
            }
        }
    }
    return evidence;
}

std::string value_or_missing(const std::optional<std::string>& value) {
    return value && !trim_text(*value).empty() ? trim_text(*value) : "<missing>";
}

bool has_metadata_text(const std::optional<std::string>& value) {
    return value && !trim_text(*value).empty();
}

bool is_non_implementation_intent(const BacklogItem& item) {
    if (!has_metadata_text(item.work_intent)) {
        return false;
    }
    return trim_text(*item.work_intent) != "implementation";
}

std::vector<std::string> missing_non_implementation_contract_fields(const BacklogItem& item) {
    std::vector<std::string> missing;
    if (!has_metadata_text(item.result_contract)) missing.push_back("result_contract");
    if (!has_metadata_text(item.evidence_requirement)) missing.push_back("evidence_requirement");
    if (!has_metadata_text(item.follow_up_policy)) missing.push_back("follow_up_policy");
    if (!has_metadata_text(item.no_go_or_defer_policy)) missing.push_back("no_go_or_defer_policy");
    return missing;
}

std::vector<std::string> branch_convergence_diagnostics(const BacklogItem& item) {
    std::vector<std::string> diagnostics;
    const auto evidenceLines = branch_convergence_evidence_lines(item);
    const auto convergenceLines = structured_branch_convergence_evidence_lines(evidenceLines);
    const auto blocked = find_blocked_convergence(evidenceLines);
    if (blocked.present) {
        diagnostics.push_back(
            "Review->Done branch convergence: blocked convergence recorded; item should remain not Done until resolved "
            "(branch=" + value_or_missing(blocked.branch) +
            "; blocker=" + value_or_missing(blocked.blocker) +
            "; reason=" + value_or_missing(blocked.reason) +
            "; next=" + value_or_missing(blocked.next) + ").");
        return diagnostics;
    }

    const bool has_target = extract_evidence_token(convergenceLines, "target_branch").has_value() ||
        extract_evidence_token(convergenceLines, "target").has_value();
    if (!has_target) {
        diagnostics.push_back(
            "Review->Done branch convergence: missing target branch evidence; record "
            "Branch convergence: target=<repo-default-branch> unless a human explicitly names another target.");
    }

    if (!extract_evidence_token(convergenceLines, "implementation_commit").has_value()) {
        diagnostics.push_back(
            "Review->Done branch convergence: missing implementation_commit=<sha> evidence.");
    }

    if (!evidence_yes(extract_evidence_token(convergenceLines, "reachable_from_target"))) {
        diagnostics.push_back(
            "Review->Done branch convergence: missing reachable_from_target=true/yes evidence for the implementation commit.");
    }

    if (!extract_evidence_token(convergenceLines, "remote_publication").has_value()) {
        diagnostics.push_back(
            "Review->Done branch convergence: missing remote_publication=<remote/ref> or true/yes evidence.");
    }

    const auto side_branch_delivery = extract_evidence_token(evidenceLines, "side_branch_delivery");
    const bool mentions_side_branch = side_branch_delivery.has_value() ||
        evidence_contains_any(evidenceLines, {"side-branch", "side branch"});
    if (mentions_side_branch) {
        const auto normalized = side_branch_delivery ? lower_copy(trim_text(*side_branch_delivery)) : "";
        if (normalized != "explicit-human-choice" && normalized != "human-approved") {
            diagnostics.push_back(
                "Review->Done branch convergence: side-branch delivery lacks explicit human choice; "
                "record side_branch_delivery=explicit-human-choice or human-approved.");
        }
    }

    const bool has_nested_gitlink = extract_evidence_token(evidenceLines, "nested_gitlink").has_value();
    const bool mentions_nested_work = evidence_contains_any(evidenceLines, {
        "nested/submodule", "submodule", "nested repo", "nested-repo", "nested work", "gitlink"
    });
    if (mentions_nested_work && !has_nested_gitlink) {
        diagnostics.push_back(
            "Review->Done branch convergence: nested/submodule work marker found without nested_gitlink evidence; "
            "record parent gitlink/submodule pointer evidence.");
    }

    return diagnostics;
}

bool has_parent_ref(const BacklogItem& item) {
    if (!item.parent) {
        return false;
    }
    const auto parent = trim_text(*item.parent);
    return !parent.empty() && parent != "~" && parent != "null";
}

std::vector<std::string> trimmed_nonempty_values(const std::vector<std::string>& values) {
    std::vector<std::string> result;
    for (const auto& value : values) {
        auto trimmed = trim_text(value);
        if (!trimmed.empty()) result.push_back(trimmed);
    }
    return result;
}

bool contains_value(const std::vector<std::string>& values, const std::string& needle) {
    return std::find(values.begin(), values.end(), needle) != values.end();
}

std::string join_values(const std::vector<std::string>& values, const std::string& separator = ",") {
    std::ostringstream out;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) out << separator;
        out << values[i];
    }
    return out.str();
}

std::string json_escape(const std::string& value) {
    std::ostringstream out;
    for (const unsigned char ch : value) {
        switch (ch) {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default: out << static_cast<char>(ch); break;
        }
    }
    return out.str();
}

std::string json_array(const std::vector<std::string>& values) {
    std::ostringstream out;
    out << "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) out << ",";
        out << "\"" << json_escape(values[i]) << "\"";
    }
    out << "]";
    return out.str();
}

std::string current_utc_timestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &time);
#else
    gmtime_r(&time, &utc);
#endif
    std::ostringstream out;
    out << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return out.str();
}

DuplicateAdmissionEvidence normalize_duplicate_admission(DuplicateAdmissionEvidence evidence) {
    evidence.search_query = trim_text(evidence.search_query);
    evidence.search_scope = trim_text(evidence.search_scope);
    evidence.decision = trim_text(evidence.decision);
    evidence.rationale = trim_text(evidence.rationale);
    evidence.candidates = trimmed_nonempty_values(evidence.candidates);
    evidence.candidates_read = trimmed_nonempty_values(evidence.candidates_read);
    return evidence;
}

void validate_duplicate_admission(const DuplicateAdmissionEvidence& evidence) {
    if (evidence.search_query.empty()) {
        throw std::runtime_error("duplicate_admission.search_query_required: pass --duplicate-search-query before creating a work item");
    }
    if (evidence.search_scope.empty()) {
        throw std::runtime_error("duplicate_admission.search_scope_required: pass --duplicate-search-scope before creating a work item");
    }
    if (evidence.decision.empty()) {
        throw std::runtime_error("duplicate_admission.decision_required: pass --duplicate-decision before creating a work item");
    }
    for (const auto& candidate : evidence.candidates) {
        if (!contains_value(evidence.candidates_read, candidate)) {
            throw std::runtime_error("duplicate_admission.candidate_unread: mark every --duplicate-candidate as read with --duplicate-candidate-read before creating");
        }
    }
    if (!evidence.candidates.empty()) {
        if (!evidence.override_requested) {
            throw std::runtime_error("duplicate_admission.override_required: pass --duplicate-override to create despite duplicate candidates");
        }
        if (evidence.rationale.empty()) {
            throw std::runtime_error("duplicate_admission.rationale_required: pass --duplicate-rationale when overriding duplicate candidates");
        }
    }
}

std::string duplicate_admission_worklog(const DuplicateAdmissionEvidence& evidence) {
    std::ostringstream out;
    out << "Duplicate admission: query=" << evidence.search_query
        << "; scope=" << evidence.search_scope
        << "; candidates=" << (evidence.candidates.empty() ? "none" : join_values(evidence.candidates))
        << "; read=" << (evidence.candidates_read.empty() ? "none" : join_values(evidence.candidates_read))
        << "; decision=" << evidence.decision
        << "; override=" << (evidence.override_requested ? "true" : "false");
    if (!evidence.rationale.empty()) out << "; rationale=" << evidence.rationale;
    return out.str();
}

void write_duplicate_admission_receipt(
    const std::filesystem::path& product_root,
    const BacklogItem& item,
    const DuplicateAdmissionEvidence& evidence,
    const std::optional<std::string>& idempotency_key
) {
    const auto canonical_product_root = std::filesystem::weakly_canonical(product_root);
    const auto receipt_dir = std::filesystem::weakly_canonical(product_root / "_meta") / "duplicate-admission";
    const auto relative_dir = receipt_dir.lexically_relative(canonical_product_root);
    if (relative_dir.empty() || *relative_dir.begin() == "..") {
        throw std::runtime_error("duplicate_admission.receipt_path_escape: duplicate admission receipt path escaped active product root");
    }
    std::filesystem::create_directories(receipt_dir);
    const auto receipt_path = receipt_dir / (item.id + ".json");
    const auto canonical_receipt_parent = std::filesystem::weakly_canonical(receipt_path.parent_path());
    const auto relative_receipt_parent = canonical_receipt_parent.lexically_relative(canonical_product_root);
    if (relative_receipt_parent.empty() || *relative_receipt_parent.begin() == "..") {
        throw std::runtime_error("duplicate_admission.receipt_path_escape: duplicate admission receipt path escaped active product root");
    }
    const auto temp_path = receipt_path.parent_path() / (item.id + ".json.tmp");
    std::ofstream out(temp_path, std::ios::binary);
    if (!out.is_open()) {
        throw std::runtime_error("duplicate_admission.receipt_write_failed: " + temp_path.string());
    }
    out << "{\n"
        << "  \"item_id\": \"" << json_escape(item.id) << "\",\n"
        << "  \"item_uid\": \"" << json_escape(item.uid) << "\",\n"
        << "  \"idempotency_key\": "
        << (idempotency_key ? "\"" + json_escape(*idempotency_key) + "\"" : "null") << ",\n"
        << "  \"recorded_at\": \"" << current_utc_timestamp() << "\",\n"
        << "  \"search_query\": \"" << json_escape(evidence.search_query) << "\",\n"
        << "  \"search_scope\": \"" << json_escape(evidence.search_scope) << "\",\n"
        << "  \"candidates\": " << json_array(evidence.candidates) << ",\n"
        << "  \"candidates_read\": " << json_array(evidence.candidates_read) << ",\n"
        << "  \"decision\": \"" << json_escape(evidence.decision) << "\",\n"
        << "  \"override_requested\": " << (evidence.override_requested ? "true" : "false") << ",\n"
        << "  \"rationale\": \"" << json_escape(evidence.rationale) << "\"\n"
        << "}\n";
    if (!out.good()) {
        throw std::runtime_error("duplicate_admission.receipt_write_failed: " + temp_path.string());
    }
    out.close();
    if (out.fail()) {
        throw std::runtime_error("duplicate_admission.receipt_write_failed: " + temp_path.string());
    }
    std::filesystem::rename(temp_path, receipt_path);
}

bool is_high_risk_item(const BacklogItem& item) {
    if (item.type == ItemType::Bug || item.type == ItemType::Issue) {
        return true;
    }
    if (item.priority && (*item.priority == "P0" || *item.priority == "P1")) {
        return true;
    }
    return text_contains_any(item.risks, {"high risk", "high-risk", "security", "data loss", "migration"});
}

IntentStackResult resolve_intent_stack_from_item(
    const CanonicalStore& store,
    const std::filesystem::path& backlog_root,
    BacklogItem current,
    int max_depth,
    BacklogIndex* index
);

std::vector<std::string> intent_transition_diagnostics(
    const CanonicalStore& store,
    const std::filesystem::path& backlog_root,
    BacklogIndex& index,
    const BacklogItem& item,
    ItemState old_state,
    ItemState new_state
) {
    std::vector<std::string> diagnostics;

    if (old_state == ItemState::Proposed && new_state == ItemState::Ready) {
        if (!has_parent_ref(item)) {
            diagnostics.push_back("Proposed->Ready intent readiness: missing parent intent; confirm this item is intentionally root-scoped.");
        }
        if (is_high_risk_item(item) && (!item.non_goals || trim_text(*item.non_goals).empty())) {
            diagnostics.push_back("Proposed->Ready intent readiness: high-risk item has no Non-Goals / Do Not constraints recorded.");
        }
    }

    if (old_state == ItemState::Ready && new_state == ItemState::InProgress) {
        const auto stack = resolve_intent_stack_from_item(store, backlog_root, item, 8, &index);
        diagnostics.push_back("Ready->InProgress intent preflight: run or review `workitem intent-template " + item.id + " --kind preflight` before implementation.");
        for (const auto& warning : stack.warnings) {
            diagnostics.push_back("Ready->InProgress intent-stack: " + warning);
        }
        if (stack.chain.size() <= 1) {
            diagnostics.push_back("Ready->InProgress intent-stack: no parent intent resolved for this item.");
        }
    }

    if (old_state == ItemState::InProgress && new_state == ItemState::Review) {
        const bool has_compliance = text_contains_any(item.intent_amendments, {"do not compliance report", "ok/warn/violation", "compliance"}) ||
            worklog_contains_any(item, {"do not compliance report", "ok/warn/violation", "compliance"});
        if (!has_compliance) {
            diagnostics.push_back("InProgress->Review intent compliance: no Do Not Compliance Report evidence detected; include compliance findings in review evidence.");
        }
        if (is_non_implementation_intent(item)) {
            const auto missing = missing_non_implementation_contract_fields(item);
            if (!missing.empty()) {
                diagnostics.push_back(
                    "InProgress->Review work intent contract: non-implementation work_intent=" +
                    trim_text(*item.work_intent) +
                    " missing " + join_values(missing, ", ") +
                    "; record result, evidence, follow-up, and no-go/defer policy before Review.");
            }
        }
    }

    if (old_state == ItemState::Review && new_state == ItemState::Done) {
        const bool has_unresolved_drift = has_unresolved_intent_alignment_evidence(item);
        if (has_unresolved_drift) {
            diagnostics.push_back("Review->Done intent alignment: unresolved drift or Do Not violation evidence detected; confirm explicit resolution before accepting Done.");
        }
        auto convergence_diagnostics = branch_convergence_diagnostics(item);
        diagnostics.insert(diagnostics.end(), convergence_diagnostics.begin(), convergence_diagnostics.end());
    }

    return diagnostics;
}

std::string intent_stack_role_for_type(ItemType type) {
    switch (type) {
        case ItemType::Initiative: return "initiative";
        case ItemType::Epic: return "epic";
        case ItemType::Feature: return "feature";
        case ItemType::UserStory: return "story";
        case ItemType::Task: return "task";
        case ItemType::SubTask: return "subtask";
        case ItemType::Bug: return "bug";
        case ItemType::Issue: return "issue";
    }
    return "item";
}

bool is_parent_work_order_type(ItemType type) {
    return type == ItemType::Initiative || type == ItemType::Epic || type == ItemType::Feature;
}

bool is_implementation_work_order_type(ItemType type) {
    return type == ItemType::Task || type == ItemType::SubTask || type == ItemType::Bug || type == ItemType::Issue || type == ItemType::UserStory;
}

bool is_allowed_parent_work_order_intent(const std::string& intent) {
    static constexpr std::array<const char*, 7> allowed = {
        "decomposition",
        "planning",
        "decision",
        "docs_only",
        "policy_contract",
        "review_admission",
        "parent_reconciliation"
    };
    return std::any_of(allowed.begin(), allowed.end(), [&](const char* allowed_intent) {
        return intent == allowed_intent;
    });
}

bool is_ambiguous_work_order_intent(const std::string& intent) {
    return intent == "auto" || intent == "default" || intent == "unspecified" || intent == "unknown" || intent == "?";
}

bool is_source_changing_work_order_intent(const std::string& intent) {
    return intent == "implementation" || intent == "source_change" || intent == "source-changing" || intent == "code";
}

bool is_item_index_markdown(const std::filesystem::path& path) {
    return path.filename().generic_string().find(".index.md") != std::string::npos;
}

std::string candidate_recommendation_for(const BacklogItem& child) {
    if (is_implementation_work_order_type(child.type) && child.state == ItemState::Ready) {
        return "route_ready_child";
    }
    if (is_implementation_work_order_type(child.type) && child.state == ItemState::Proposed) {
        return "ready_gate_child";
    }
    return "consider_child";
}

std::vector<WorkOrderAdmissionCandidateChild> collect_work_order_candidate_children(
    const CanonicalStore& store,
    const BacklogItem& parent
) {
    std::vector<WorkOrderAdmissionCandidateChild> children;
    for (const auto& path : store.list_items()) {
        if (is_item_index_markdown(path)) {
            continue;
        }
        const auto child = store.read_metadata(path);
        if (!child.parent) {
            continue;
        }
        const auto parent_ref = trim_text(*child.parent);
        if (parent_ref != parent.id && parent_ref != parent.uid) {
            continue;
        }

        WorkOrderAdmissionCandidateChild candidate;
        candidate.id = child.id;
        candidate.type = to_string(child.type);
        candidate.state = to_string(child.state);
        candidate.title = child.title;
        candidate.work_intent = child.work_intent ? trim_text(*child.work_intent) : "";
        candidate.recommendation = candidate_recommendation_for(child);
        children.push_back(candidate);
    }
    std::sort(children.begin(), children.end(), [](const auto& left, const auto& right) {
        return left.id < right.id;
    });
    return children;
}

bool has_candidate_recommendation(
    const std::vector<WorkOrderAdmissionCandidateChild>& children,
    const std::string& recommendation
) {
    return std::any_of(children.begin(), children.end(), [&](const auto& child) {
        return child.recommendation == recommendation;
    });
}

WorkOrderAdmissionResult make_admission_result(
    const BacklogItem& item,
    const std::string& requested_intent,
    const std::string& effective_intent
) {
    WorkOrderAdmissionResult result;
    result.item_id = item.id;
    result.item_type = to_string(item.type);
    result.requested_intent = requested_intent;
    result.effective_intent = effective_intent;
    result.starts_agent = false;
    result.dispatches_work = false;
    return result;
}

std::string path_for_diagnostic(
    const std::filesystem::path& path,
    const std::filesystem::path& product_root
) {
    const auto normalized_path = normalize_path(path);
    const auto normalized_root = normalize_path(product_root);
    std::error_code ec;
    auto relative = std::filesystem::relative(normalized_path, normalized_root, ec);
    if (!ec && !relative.empty() && !relative.is_absolute()) {
        bool escapes_root = false;
        for (const auto& component : relative) {
            if (component == "..") {
                escapes_root = true;
                break;
            }
        }
        if (!escapes_root) {
            return "active-root/" + relative.generic_string();
        }
    }

    const auto filename = normalized_path.filename().generic_string();
    if (!filename.empty()) {
        return "outside-active-root/" + filename;
    }
    return "outside-active-root/<redacted>";
}

std::string diagnostic_path_list(
    const std::vector<std::filesystem::path>& paths,
    const std::filesystem::path& product_root
) {
    if (paths.empty()) {
        return "<none>";
    }

    const std::size_t max_paths = 5;
    const std::size_t shown = std::min(paths.size(), max_paths);
    std::string result;
    for (std::size_t i = 0; i < shown; ++i) {
        if (i > 0) result += "; ";
        result += path_for_diagnostic(paths[i], product_root);
    }
    if (paths.size() > max_paths) {
        result += "; ... and " + std::to_string(paths.size() - max_paths) + " more";
    }
    return result;
}

std::vector<std::filesystem::path> item_paths_for_diagnostic(
    const std::vector<BacklogItem>& items
) {
    std::vector<std::filesystem::path> paths;
    for (const auto& item : items) {
        if (item.file_path) {
            paths.push_back(*item.file_path);
        }
    }
    return paths;
}

std::string item_id_type_code(const std::string& id) {
    const auto first_dash = id.find('-');
    if (first_dash == std::string::npos) {
        return {};
    }
    const auto second_dash = id.find('-', first_dash + 1);
    if (second_dash == std::string::npos) {
        return {};
    }
    return id.substr(first_dash + 1, second_dash - first_dash - 1);
}

void validate_remap_target_id(
    const CanonicalStore& store,
    const BacklogItem& item,
    const std::string& new_id,
    const std::filesystem::path& product_root
) {
    const auto parsed = RefParser::parse_display_id(new_id);
    if (!parsed || parsed->raw != new_id) {
        throw std::runtime_error(
            "duplicate_item_id.remap_target_invalid: new item id has invalid format: " +
            new_id + " (expected <PREFIX>-<TYPE>-<NUMBER> with at least four digits)");
    }
    if (new_id == item.id) {
        throw std::runtime_error("duplicate_item_id.remap_target_same: new item id matches current id: " + new_id);
    }
    if (item_id_type_code(new_id) != item_id_type_code(item.id)) {
        throw std::runtime_error(
            "duplicate_item_id.remap_target_type_mismatch: new item id type code must match current item type: " +
            item.id + " -> " + new_id);
    }

    const auto existing_target_paths = store.find_item_paths_by_id(new_id);
    if (!existing_target_paths.empty()) {
        throw std::runtime_error(
            "duplicate_item_id.remap_target_exists: target item id " + new_id +
            " already exists in active product root at " +
            diagnostic_path_list(existing_target_paths, product_root) +
            "; choose an unused id or repair duplicate bare IDs before retrying");
    }
}

struct ParentIndexedRead {
    std::optional<BacklogItem> item;
    bool stale_indexed_path = false;
    std::string stale_reason;
};

ParentIndexedRead read_indexed_item_if_active(
    const CanonicalStore& store,
    const std::filesystem::path& product_root,
    const std::optional<std::filesystem::path>& indexed_path,
    const std::string& parent_ref
) {
    ParentIndexedRead outcome;
    if (!indexed_path) {
        return outcome;
    }
    if (!is_inside_root(*indexed_path, product_root)) {
        outcome.stale_indexed_path = true;
        outcome.stale_reason =
            "indexed path is outside active product root: " +
            path_for_diagnostic(*indexed_path, product_root);
        return outcome;
    }
    if (!std::filesystem::exists(*indexed_path)) {
        outcome.stale_indexed_path = true;
        outcome.stale_reason =
            "indexed path no longer exists on disk: " +
            path_for_diagnostic(*indexed_path, product_root);
        return outcome;
    }
    auto item = store.read(*indexed_path);
    if (item.id != parent_ref && item.uid != parent_ref) {
        outcome.stale_indexed_path = true;
        outcome.stale_reason =
            "indexed file no longer matches parent ref id/uid: " +
            path_for_diagnostic(*indexed_path, product_root);
        return outcome;
    }
    outcome.item = item;
    return outcome;
}

BacklogItem require_unique_parent(
    const std::vector<BacklogItem>& matches,
    const std::vector<std::string>& read_failures,
    const std::filesystem::path& product_root,
    const std::string& parent_ref,
    bool saw_stale_indexed_path,
    const std::string& stale_indexed_path_reason
) {
    if (matches.size() == 1) {
        return matches.front();
    }

    if (matches.size() > 1) {
        throw std::runtime_error(
            "duplicate_item_id.ambiguous_ref: parent item reference " +
            parent_ref_for_diagnostic(parent_ref) + " matched " +
            std::to_string(matches.size()) + " items: " +
            diagnostic_path_list(item_paths_for_diagnostic(matches), product_root) +
            "; use a UID/path-qualified recovery flow or repair duplicate bare IDs before retrying");
    }

    std::string message =
        "Parent item not found in active product root: " + parent_ref_for_diagnostic(parent_ref);
    if (saw_stale_indexed_path) {
        message += " (stale index/path cache: " + stale_indexed_path_reason + ")";
    }
    if (!read_failures.empty()) {
        const std::size_t max_failures = 3;
        message += " (read errors while scanning active items: ";
        const std::size_t shown = std::min(read_failures.size(), max_failures);
        for (std::size_t i = 0; i < shown; ++i) {
            if (i > 0) message += "; ";
            message += read_failures[i];
        }
        if (read_failures.size() > max_failures) {
            message += "; ... and " + std::to_string(read_failures.size() - max_failures) + " more";
        }
        message += ")";
    }
    throw std::runtime_error(message);
}

BacklogItem resolve_parent_by_identity(
    const CanonicalStore& store,
    const std::filesystem::path& product_root,
    const std::string& parent_ref,
    bool saw_stale_indexed_path,
    const std::string& stale_indexed_path_reason,
    const std::vector<std::filesystem::path>* verified_paths = nullptr
) {
    diagnostics::ScopedMutationSpan span("workitem.resolve_parent_by_identity", parent_ref);
    std::vector<BacklogItem> matches;
    std::vector<std::string> read_failures;
    const auto paths = verified_paths ? *verified_paths : store.list_items();
    for (const auto& path : paths) {
        try {
            auto item = store.read_metadata(path);
            if (item.id == parent_ref || item.uid == parent_ref) {
                matches.push_back(std::move(item));
            }
        } catch (const std::exception&) {
            read_failures.push_back(path_for_diagnostic(path, product_root) + ": read failure");
        } catch (...) {
            read_failures.push_back(path_for_diagnostic(path, product_root) + ": unknown read failure");
        }
    }
    const auto selected = require_unique_parent(matches, read_failures, product_root, parent_ref,
        saw_stale_indexed_path, stale_indexed_path_reason);
    const auto live = store.read(*selected.file_path);
    if (live.id != selected.id || live.uid != selected.uid ||
        live.type != selected.type || live.parent != selected.parent) {
        throw std::runtime_error("hierarchy.parent_identity_changed: parent changed during canonical revalidation");
    }
    return live;
}

BacklogItem resolve_parent_item(
    BacklogIndex& index,
    const CanonicalStore& store,
    const std::filesystem::path& product_root,
    const std::string& parent_ref
) {
    bool saw_stale_indexed_path = false;
    std::string stale_indexed_path_reason;

    auto id_path = index.get_path_by_id(parent_ref);
    auto id_attempt = read_indexed_item_if_active(store, product_root, id_path, parent_ref);
    if (id_attempt.item) {
        return *id_attempt.item;
    }
    if (id_attempt.stale_indexed_path) {
        saw_stale_indexed_path = true;
        stale_indexed_path_reason = id_attempt.stale_reason;
    }

    auto uid_path = index.get_path_by_uid(parent_ref);
    auto uid_attempt = read_indexed_item_if_active(store, product_root, uid_path, parent_ref);
    if (uid_attempt.item) {
        return *uid_attempt.item;
    }
    if (uid_attempt.stale_indexed_path && !saw_stale_indexed_path) {
        saw_stale_indexed_path = true;
        stale_indexed_path_reason = uid_attempt.stale_reason;
    }

    return resolve_parent_by_identity(
        store,
        product_root,
        parent_ref,
        saw_stale_indexed_path,
        stale_indexed_path_reason
    );
}

bool is_empty_parent_ref(const std::string& parent_ref) {
    const auto normalized = lower_copy(trim_text(parent_ref));
    return normalized.empty() || normalized == "none" || normalized == "null" || normalized == "~";
}

std::vector<ItemType> allowed_parent_types_for(ItemType child_type) {
    switch (child_type) {
        case ItemType::Initiative:
            return {};
        case ItemType::Epic:
            return {ItemType::Initiative};
        case ItemType::Feature:
            return {ItemType::Initiative, ItemType::Epic};
        case ItemType::UserStory:
            return {ItemType::Feature, ItemType::Epic};
        case ItemType::Task:
            return {ItemType::UserStory, ItemType::Feature, ItemType::Epic};
        case ItemType::SubTask:
            return {ItemType::Task};
        case ItemType::Bug:
        case ItemType::Issue:
            return {ItemType::Task, ItemType::Feature, ItemType::Epic, ItemType::Initiative};
    }
    return {};
}

std::string allowed_parent_types_text(ItemType child_type) {
    const auto allowed = allowed_parent_types_for(child_type);
    if (allowed.empty()) {
        return "no structural parent";
    }

    std::vector<std::string> names;
    names.reserve(allowed.size());
    for (const auto type : allowed) {
        names.push_back(to_string(type));
    }
    return join_values(names, ", ");
}

bool is_allowed_parent_type(ItemType child_type, ItemType parent_type) {
    const auto allowed = allowed_parent_types_for(child_type);
    return std::find(allowed.begin(), allowed.end(), parent_type) != allowed.end();
}

// Admission scans are pre-write and share these limits across recovery passes.
// Keep canonical marker verification; never substitute a disposable index for it.
struct CreateRequestScanBudget {
    static constexpr std::size_t maximum_item_bytes = 64 * 1024;
    static constexpr std::size_t maximum_total_bytes = 128 * 1024 * 1024;
    static constexpr std::size_t maximum_files = 32768;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(25);
    std::size_t files = 0;
    std::size_t bytes = 0;

    bool deadline_reached() const {
        return std::chrono::steady_clock::now() >= deadline;
    }

    void check() const {
        if (files >= maximum_files || bytes >= maximum_total_bytes || deadline_reached()) {
            throw std::runtime_error(
                "item_create.request_scan_budget_exceeded: canonical request verification did not complete; no new item allocated");
        }
    }
};

struct CreateRequestScanEntry {
    std::optional<BacklogItem> item;
    std::size_t bytes_read = 0;
};

template <typename Visitor>
void visit_create_request_metadata(
    const std::filesystem::path& root,
    CreateRequestScanBudget& budget,
    Visitor&& visitor
) {
    constexpr std::size_t maximum_batch_size = 128;
    constexpr std::size_t maximum_workers = 8;
    budget.check();
    const CanonicalStore candidate_store(root);
    const auto paths = candidate_store.list_items();
    for (std::size_t offset = 0; offset < paths.size();) {
        budget.check();
        const auto remaining_bytes = CreateRequestScanBudget::maximum_total_bytes - budget.bytes;
        const auto item_byte_limit = std::min(CreateRequestScanBudget::maximum_item_bytes, remaining_bytes);
        // Reserve each read's full cap before starting the batch. Near the
        // aggregate limit a single read uses only the remaining allowance.
        const auto batch_size = std::min({maximum_batch_size, paths.size() - offset,
            CreateRequestScanBudget::maximum_files - budget.files, remaining_bytes / item_byte_limit});
        std::vector<CreateRequestScanEntry> entries(batch_size);
        std::atomic<std::size_t> next{0};
        const auto read_entries = [&]() {
            while (true) {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= entries.size() || budget.deadline_reached()) {
                    return;
                }
                auto& entry = entries[index];
                try {
                    entry.item = candidate_store.read_metadata_bounded(
                        paths[offset + index], item_byte_limit, &entry.bytes_read);
                } catch (const std::exception&) {
                    // Treat any failed read as unreadable in traversal order below.
                }
            }
        };
        std::vector<std::future<void>> workers;
        for (std::size_t worker = 1; worker < std::min(maximum_workers, batch_size); ++worker) {
            workers.push_back(std::async(std::launch::async, read_entries));
        }
        read_entries();
        for (auto& worker : workers) {
            worker.get();
        }

        // Apply evidence in the original traversal order once reads have joined.
        for (std::size_t index = 0; index < entries.size(); ++index) {
            budget.check();
            auto& entry = entries[index];
            if (!entry.item) {
                throw std::runtime_error(
                    "item_create.request_scan_unreadable: cannot verify bounded canonical frontmatter at " +
                    path_for_diagnostic(paths[offset + index], root));
            }
            budget.bytes += entry.bytes_read;
            ++budget.files;
            visitor(std::move(*entry.item));
        }
        offset += entries.size();
    }
    // Include a slow final read, before using its result for admission.
    if (budget.deadline_reached()) {
        throw std::runtime_error("item_create.request_scan_budget_exceeded: canonical request verification deadline exceeded");
    }
}

// This inventory exists only inside one locked create. It is consumed by the
// first request scan; recovery and the final parent check always read afresh.
struct CreateParentMetadata {
    struct RootIdentity {
        std::filesystem::path canonical_path;
        std::uint64_t device;
        std::uint64_t file;
        bool operator==(const RootIdentity&) const = default;
    };
    RootIdentity root_identity;
    std::vector<BacklogItem> items;

    static RootIdentity resolve_root(const std::filesystem::path& root) {
        std::error_code error;
        auto resolved = std::filesystem::canonical(root, error);
        if (error || resolved.empty()) {
            throw std::runtime_error("item_create.request_root_unverified");
        }
#ifdef _WIN32
        const auto handle = CreateFileW(resolved.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("item_create.request_root_unverified");
        }
        BY_HANDLE_FILE_INFORMATION information{};
        const bool queried = GetFileInformationByHandle(handle, &information) != 0;
        CloseHandle(handle);
        if (!queried || !(information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            throw std::runtime_error("item_create.request_root_unverified");
        }
        return {resolved, information.dwVolumeSerialNumber,
            (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32) | information.nFileIndexLow};
#else
        struct stat information{};
        if (::stat(resolved.c_str(), &information) != 0 || !S_ISDIR(information.st_mode)) {
            throw std::runtime_error("item_create.request_root_unverified");
        }
        return {resolved, static_cast<std::uint64_t>(information.st_dev),
            static_cast<std::uint64_t>(information.st_ino)};
#endif
    }

    void verify_root(const std::filesystem::path& root) const {
        if (resolve_root(root) != root_identity) {
            throw std::runtime_error("item_create.request_root_changed");
        }
    }

    BacklogItem resolve_parent(
        const std::filesystem::path& root,
        const std::string& ref
    ) const {
        verify_root(root);
        std::vector<BacklogItem> matches;
        for (const auto& item : items) {
            if (item.id == ref || item.uid == ref) matches.push_back(item);
        }
        return require_unique_parent(matches, {}, root, ref, false, "");
    }

    BacklogItem read_live_parent(
        const CanonicalStore& store,
        const std::filesystem::path& root,
        const BacklogItem& candidate
    ) const {
        const auto live = store.read(*candidate.file_path);
        if (live.id != candidate.id || live.uid != candidate.uid ||
            live.type != candidate.type || live.parent != candidate.parent ||
            live.external != candidate.external) {
            throw std::runtime_error("hierarchy.parent_identity_changed: parent changed during metadata admission");
        }
        verify_root(root);
        return live;
    }
};

class CreateMutationIndexes {
public:
    explicit CreateMutationIndexes(BacklogIndex& active) : active_(active) {}

    BacklogIndex* for_root(const std::filesystem::path& registered_root, bool active_root) {
        if (active_root) {
            return &active_;
        }
        auto [entry, inserted] = siblings_.try_emplace(registered_root);
        if (inserted) {
            entry->second = active_.open_sibling_mutation_index(registered_root);
        }
        return entry->second.get();
    }

private:
    BacklogIndex& active_;
    std::map<std::filesystem::path, std::unique_ptr<BacklogIndex>> siblings_;
};

std::optional<BacklogItem> find_created_request(
    const std::vector<std::filesystem::path>& product_roots,
    const std::filesystem::path& active_root,
    const std::string& request_key,
    const std::string& request_payload,
    CreateRequestScanBudget& budget,
    CreateMutationIndexes& indexes,
    const std::optional<std::string>& reserved_id = std::nullopt,
    const std::optional<std::string>& reserved_uid = std::nullopt,
    const CreateParentMetadata* parent_metadata = nullptr
) {
    diagnostics::ScopedMutationSpan span("workitem.create_item.request_scan");
    if (parent_metadata) parent_metadata->verify_root(active_root);
    std::optional<BacklogItem> found;
    for (const auto& root : product_roots) {
        const auto inspect = [&](const BacklogItem& candidate) {
            const auto key = candidate.external.find("create_request_key");
            if (key == candidate.external.end() || key->second != request_key) {
                return;
            }
            const auto signature = candidate.external.find("create_request_payload");
            if (signature == candidate.external.end() || signature->second != request_payload) {
                throw std::runtime_error(
                    "item_create.idempotency_conflict: request key already belongs to a different create request at " +
                    path_for_diagnostic(*candidate.file_path, root));
            }
            if (reserved_id && candidate.id != *reserved_id) {
                throw std::runtime_error(
                    "item_create.reservation_identity_conflict: request key maps to " +
                    *reserved_id + " but canonical item is " + candidate.id);
            }
            if (reserved_uid && candidate.uid != *reserved_uid) {
                throw std::runtime_error(
                    "item_create.reservation_identity_conflict: canonical UID differs from the reserved request UID");
            }
            if (found && (found->id != candidate.id || found->uid != candidate.uid)) {
                throw std::runtime_error(
                    "item_create.request_identity_conflict: request key matches different canonical item UIDs");
            }
            if (!found || normalize_path(root) == normalize_path(active_root)) {
                found = candidate;
            }
        };
        const bool active = normalize_path(root) == normalize_path(active_root);
        if (parent_metadata && active) {
            parent_metadata->verify_root(active_root);
            for (const auto& candidate : parent_metadata->items) inspect(candidate);
        } else {
            auto* mutation_index = indexes.for_root(root, active);
            const auto paths = mutation_index
                ? mutation_index->verified_mutation_paths(root, request_key, true)
                : std::nullopt;
            if (paths) {
                const CanonicalStore candidate_store(root);
                for (const auto& path : *paths) {
                    const auto candidate = candidate_store.read_metadata_bounded(
                        path, CreateRequestScanBudget::maximum_item_bytes, nullptr);
                    const auto key = candidate.external.find("create_request_key");
                    if (key == candidate.external.end() || key->second != request_key) {
                        throw std::runtime_error("item_create.request_projection_changed");
                    }
                    inspect(candidate);
                }
                continue;
            }
            visit_create_request_metadata(root, budget, inspect);
        }
    }
    // A slow final read must not slip through the deadline into allocation.
    if (budget.deadline_reached()) {
        throw std::runtime_error("item_create.request_scan_budget_exceeded: canonical request verification deadline exceeded");
    }
    return found;
}

bool same_item_identity(const BacklogItem& left, const BacklogItem& right) {
    if (!left.id.empty() && left.id == right.id) {
        return true;
    }
    return !left.uid.empty() && left.uid == right.uid;
}

template <typename ResolveAncestor>
void validate_parent_relationship(
    ResolveAncestor&& resolve_ancestor,
    const BacklogItem& item,
    const BacklogItem& parent_item
) {
    if (!is_allowed_parent_type(item.type, parent_item.type)) {
        throw std::runtime_error(
            "hierarchy.parent_type_invalid: " + to_string(item.type) +
            " parent must be " + allowed_parent_types_text(item.type) +
            "; got " + to_string(parent_item.type) + " (" + parent_item.id + ")");
    }

    std::set<std::string> seen;
    BacklogItem current = parent_item;
    while (true) {
        if (same_item_identity(current, item)) {
            throw std::runtime_error(
                "hierarchy.parent_cycle: proposed parent " + parent_item.id +
                " is the item itself or a descendant of " + item.id);
        }

        const std::string current_identity = !current.uid.empty() ? current.uid : current.id;
        if (!seen.insert(current_identity).second) {
            throw std::runtime_error(
                "hierarchy.parent_cycle: proposed parent chain already contains a cycle at " + current.id);
        }

        if (!current.parent || is_empty_parent_ref(*current.parent)) {
            return;
        }

        try {
            current = resolve_ancestor(*current.parent);
        } catch (const std::exception& ex) {
            throw std::runtime_error(
                "hierarchy.parent_cycle_unverified: cannot verify proposed parent chain at " +
                current.id + " parent " + parent_ref_for_diagnostic(*current.parent) +
                " (" + ex.what() + ")");
        }
    }
}

} // namespace

CreateItemResult WorkitemOps::create_item(
    BacklogIndex& index,
    const std::filesystem::path& backlog_root,
    const std::string& prefix,
    ItemType type,
    const std::string& title,
    const std::string& agent,
    std::optional<std::string> parent,
    std::string priority,
    std::vector<std::string> tags,
    std::string area,
    std::string iteration,
    std::optional<std::string> owner,
    std::optional<std::string> reviewer,
    std::string owner_source,
    std::string reviewer_source,
    DuplicateAdmissionEvidence duplicate_admission,
    std::optional<std::string> idempotency_key,
    std::optional<std::string> request_context_sha256
) {
    diagnostics::ScopedMutationSpan total_span("workitem.create_item.total", title);
    CanonicalStore store(backlog_root);
    auto normalized_duplicate_admission = normalize_duplicate_admission(std::move(duplicate_admission));
    validate_duplicate_admission(normalized_duplicate_admission);
    if (idempotency_key) {
        if (idempotency_key->empty() || idempotency_key->size() > 120 ||
            !std::all_of(idempotency_key->begin(), idempotency_key->end(), [](unsigned char ch) {
                return (ch >= 'a' && ch <= 'z') ||
                    (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') ||
                    ch == '_' || ch == '-' || ch == '.' || ch == ':';
            })) {
            throw std::runtime_error(
                "item_create.idempotency_key_invalid: use 1..120 ASCII letters, digits, underscore, dash, dot, or colon");
        }
    }
    if (request_context_sha256 && (!idempotency_key || request_context_sha256->size() != 64U ||
        request_context_sha256->find_first_not_of("0123456789abcdef") != std::string::npos)) {
        throw std::runtime_error(
            "item_create.request_context_invalid: request context requires an idempotency key and lowercase SHA-256");
    }

    if (!is_inside_root(backlog_root / "_meta" / "duplicate-admission", backlog_root)) {
        throw std::runtime_error(
            "duplicate_admission.receipt_path_escape: duplicate admission receipt path escaped active product root");
    }

    const auto reservation_context = find_shared_id_reservation_context(backlog_root);
    std::optional<CreateRequestLock> request_lock;
    if (idempotency_key) {
        const auto lock_path = reservation_context
            ? reservation_context->git_common_dir / "kano" / "backlog-id-reservations.create.lock"
            : backlog_root / ".cache" / "id-create.lock";
        if (!reservation_context && !is_inside_root(lock_path, backlog_root)) {
            throw std::runtime_error("item_create.request_lock_path_escape");
        }
        request_lock.emplace(lock_path);
    }
    const auto request_roots = reservation_context
        ? registered_product_roots(*reservation_context)
        : std::vector<std::filesystem::path>{backlog_root};
    CreateRequestScanBudget request_scan_budget;
    CreateMutationIndexes mutation_indexes(index);
    std::optional<CreateParentMetadata> parent_metadata;
    std::optional<CreateParentMetadata::RootIdentity> parent_root_identity;
    std::optional<std::vector<std::filesystem::path>> indexed_parent_paths;
    if (parent && !is_empty_parent_ref(*parent)) {
        parent_root_identity = CreateParentMetadata::resolve_root(backlog_root);
        indexed_parent_paths = index.verified_mutation_paths(backlog_root, *parent);
    }
    if (idempotency_key && parent && !is_empty_parent_ref(*parent) && !indexed_parent_paths) {
        diagnostics::ScopedMutationSpan span("workitem.create_item.parent_request_scan");
        parent_metadata.emplace();
        parent_metadata->root_identity = *parent_root_identity;
        visit_create_request_metadata(backlog_root, request_scan_budget,
            [&](BacklogItem item) { parent_metadata->items.push_back(std::move(item)); });
        parent_metadata->verify_root(backlog_root);
    }
    std::optional<BacklogItem> parent_identity;
    if (parent && !is_empty_parent_ref(*parent)) {
        const auto resolve_initial_parent = [&](const std::string& ref) {
            return parent_metadata ? parent_metadata->resolve_parent(backlog_root, ref)
                : resolve_parent_by_identity(store, backlog_root, ref, false, "",
                    indexed_parent_paths ? &*indexed_parent_paths : nullptr);
        };
        parent_identity = resolve_initial_parent(*parent);
        // A canonical-ID lookup already checked all ID/UID matches. A UID
        // input still needs the ID lookup to reject a duplicated display ID.
        if (*parent != parent_identity->id) {
            indexed_parent_paths = index.verified_mutation_paths(backlog_root, parent_identity->id);
            const auto parent_by_id = resolve_initial_parent(parent_identity->id);
            if (parent_by_id.uid != parent_identity->uid) {
                throw std::runtime_error("hierarchy.parent_identity_conflict: parent ID and UID resolve differently");
            }
        }
        if (parent_metadata) {
            // Metadata identifies the only candidate; verify its live canonical
            // identity and hierarchy before normalizing the request payload.
            parent_identity = parent_metadata->read_live_parent(store, backlog_root, *parent_identity);
        }
        BacklogItem child_proposal;
        child_proposal.type = type;
        validate_parent_relationship([&](const std::string& ref) {
            if (parent_metadata) {
                const auto resolved = RefParser::parse(ref);
                if (resolved && (std::holds_alternative<DisplayIdRef>(*resolved) ||
                                 std::holds_alternative<UuidRef>(*resolved))) {
                    const auto canonical_ref = std::holds_alternative<DisplayIdRef>(*resolved)
                        ? std::get<DisplayIdRef>(*resolved).raw : std::get<UuidRef>(*resolved).uuid;
                    const auto candidate = parent_metadata->resolve_parent(backlog_root, canonical_ref);
                    return parent_metadata->read_live_parent(store, backlog_root, candidate);
                }
            }
            return resolve_item_or_throw(store, backlog_root, ref, &index);
        }, child_proposal, *parent_identity);
        parent = parent_identity->id;
    }
    
    // 1. Generate ID and UID
    std::string type_code;
    switch (type) {
        case ItemType::Initiative: type_code = "INIT"; break;
        case ItemType::Epic: type_code = "EPIC"; break;
        case ItemType::Feature: type_code = "FTR"; break;
        case ItemType::UserStory: type_code = "USR"; break;
        case ItemType::Task: type_code = "TSK"; break;
        case ItemType::SubTask: type_code = "SUBTSK"; break;
        case ItemType::Bug: type_code = "BUG"; break;
        case ItemType::Issue: type_code = "ISS"; break;
    }

    std::optional<BacklogIndex> shared_reservations;
    if (reservation_context) {
        const auto reservation_db = reservation_context->git_common_dir /
            "kano" / "backlog-id-reservations.db";
        shared_reservations.emplace(reservation_db);
        shared_reservations->initialize();
    }
    std::string request_payload;
    std::string scoped_request_key;
    const auto replay_result = [&](const BacklogItem& existing, int reserved_number) -> CreateItemResult {
        if (!existing.file_path) {
            throw std::runtime_error("item_create.request_readback_missing_path");
        }
        for (const auto& root : request_roots) {
            if (!is_inside_root(*existing.file_path, root)) {
                continue;
            }
            const auto receipt = root / "_meta" / "duplicate-admission" / (existing.id + ".json");
            if (!is_inside_root(receipt, root)) {
                throw std::runtime_error("duplicate_admission.receipt_path_escape");
            }
            if (!std::filesystem::exists(receipt)) {
                if (normalize_path(root) != normalize_path(backlog_root)) {
                    throw std::runtime_error("item_create.request_receipt_missing_in_other_checkout");
                }
                write_duplicate_admission_receipt(
                    root, existing, normalized_duplicate_admission, idempotency_key);
            }
            std::ifstream receipt_input(receipt);
            Json::Value receipt_json;
            Json::CharReaderBuilder reader;
            std::string parse_errors;
            if (!receipt_input || !Json::parseFromStream(
                    reader, receipt_input, &receipt_json, &parse_errors) ||
                receipt_json["item_id"].asString() != existing.id ||
                receipt_json["item_uid"].asString() != existing.uid ||
                receipt_json["idempotency_key"].asString() != *idempotency_key) {
                throw std::runtime_error("item_create.request_receipt_identity_mismatch");
            }
            const auto confirmed = CanonicalStore(root).read(*existing.file_path);
            const auto confirmed_key = confirmed.external.find("create_request_key");
            const auto confirmed_payload = confirmed.external.find("create_request_payload");
            if (confirmed.id != existing.id || confirmed.uid != existing.uid ||
                confirmed.type != existing.type || confirmed_key == confirmed.external.end() ||
                confirmed_key->second != *idempotency_key ||
                confirmed_payload == confirmed.external.end() ||
                confirmed_payload->second != request_payload) {
                throw std::runtime_error("item_create.request_readback_mismatch");
            }
            auto& reservations = shared_reservations ? *shared_reservations : index;
            reservations.commit_reservation(prefix, type_code, reserved_number);
            return {confirmed.id, confirmed.uid, *confirmed.file_path,
                confirmed.type, true, true, true, true};
        }
        throw std::runtime_error("item_create.request_path_outside_registered_roots");
    };
    if (idempotency_key) {
        std::string signature_input;
        const auto append = [&](const std::string& value) {
            signature_input += std::to_string(value.size()) + ":" + value;
        };
        for (const auto& value : {prefix, type_code, title, agent,
                 parent.value_or(""), priority, area, iteration,
                 owner.value_or(""), reviewer.value_or(""),
                 owner_source, reviewer_source,
                 normalized_duplicate_admission.search_query,
                 normalized_duplicate_admission.search_scope,
                 normalized_duplicate_admission.decision,
                 normalized_duplicate_admission.rationale}) {
            append(value);
        }
        append(normalized_duplicate_admission.override_requested ? "true" : "false");
        append(std::to_string(normalized_duplicate_admission.candidates.size()));
        for (const auto& candidate : normalized_duplicate_admission.candidates) {
            append(candidate);
        }
        append(std::to_string(normalized_duplicate_admission.candidates_read.size()));
        for (const auto& candidate : normalized_duplicate_admission.candidates_read) {
            append(candidate);
        }
        append(std::to_string(tags.size()));
        for (const auto& tag : tags) {
            append(tag);
        }
        if (request_context_sha256) {
            append("request-context-sha256-v1");
            append(*request_context_sha256);
        }
        request_payload = std::move(signature_input);
        if (reservation_context) {
            const auto product_ref =
                reservation_context->product_relative_path.generic_string();
            scoped_request_key = std::to_string(product_ref.size()) + ":" +
                product_ref + *idempotency_key;
        } else {
            scoped_request_key = *idempotency_key;
        }
        if (scoped_request_key.size() > 256) {
            throw std::runtime_error("item_create.idempotency_scope_too_long");
        }

    }

    const auto populate_creation_metadata = [&](BacklogItem& item) {
        item.state = ItemState::Proposed;
        item.priority = priority;
        item.area = area;
        item.iteration = iteration;
        item.tags = tags;
        if (owner && !owner->empty()) {
            item.owner = *owner;
            if (!owner_source.empty()) {
                item.external["owner_source"] = owner_source;
            }
        }
        if (reviewer && !reviewer->empty()) {
            item.external["reviewer"] = *reviewer;
            if (!reviewer_source.empty()) {
                item.external["reviewer_source"] = reviewer_source;
            }
        }
        if (idempotency_key) {
            item.external["create_request_key"] = *idempotency_key;
            item.external["create_request_payload"] = request_payload;
        }
    };
    // Check the exact serializer before any ID/UID reservation. The largest
    // supported numeric ID leaves room for allocation growth; UUID/date widths
    // are fixed. Apply this to non-idempotent creates too: they share the store.
    auto metadata_preview = store.create(
        prefix, type, title, std::numeric_limits<int>::max(), parent);
    populate_creation_metadata(metadata_preview);
    // render_item_body appends the newline completing the closing delimiter.
    if (TemplateOps::render_frontmatter(metadata_preview).size() >=
        CreateRequestScanBudget::maximum_item_bytes) {
        throw std::runtime_error(
            "item_create.generated_metadata_limit_exceeded: canonical frontmatter exceeds the " +
            std::to_string(CreateRequestScanBudget::maximum_item_bytes) +
            "-byte request scan limit; no ID reserved or canonical item written");
    }
    auto& reservations = shared_reservations ? *shared_reservations : index;
    std::optional<BacklogIndex::IdReservationResult> request_reservation;
    if (idempotency_key) {
        try {
            request_reservation = reservations.find_request_reservation(
                prefix, type_code, scoped_request_key, request_payload);
        } catch (const std::runtime_error& ex) {
            if (std::string_view(ex.what()) == "reserved_id_request_payload_conflict") {
                throw std::runtime_error(
                    "item_create.idempotency_conflict: request key already belongs to a different create request");
            }
            throw;
        }
    }
    // Pending reservations are checked against a fresh canonical inventory
    // below. They already own their number and do not need new allocation.
    const bool recover_pending = request_reservation && !request_reservation->committed_request;
    if (idempotency_key && !recover_pending) {
        const auto existing = find_created_request(
            request_roots, backlog_root, *idempotency_key, request_payload, request_scan_budget,
            mutation_indexes, std::nullopt, std::nullopt, parent_metadata ? &*parent_metadata : nullptr);
        if (existing) {
            if (!request_reservation) {
                throw std::runtime_error(
                    "item_create.request_marker_without_reservation: canonical marker has no durable request authority");
            }
            std::ostringstream reserved_id;
            reserved_id << prefix << '-' << type_code << '-'
                        << std::setfill('0') << std::setw(4) << request_reservation->number;
            if (existing->id != reserved_id.str() || request_reservation->uid.empty() ||
                existing->uid != request_reservation->uid) {
                throw std::runtime_error(
                    "item_create.reservation_identity_conflict: canonical marker differs from the durable reserved ID or UID");
            }
            return replay_result(*existing, request_reservation->number);
        }
    }
    parent_metadata.reset();
    
    std::optional<int> indexed_max;
    if (!recover_pending && (reservation_context || !index.has_sequence(prefix, type_code))) {
        indexed_max = index.verified_allocation_maximum(backlog_root, prefix, type_code);
    }
    const auto active_maximum = [&] {
        return indexed_max ? *indexed_max : store.get_max_id_number(prefix, type);
    };
    if (!recover_pending && !index.has_sequence(prefix, type_code)) {
        diagnostics::ScopedMutationSpan span("workitem.create_item.seed_sequence", prefix + "-" + type_code);
        index.ensure_sequence_at_least(prefix, type_code, active_maximum());
    }

    if (reservation_context && !recover_pending) {
        diagnostics::ScopedMutationSpan span("workitem.create_item.seed_shared_reservation", prefix + "-" + type_code);
        int registered_max = active_maximum();
        for (const auto& product_root : request_roots) {
            if (normalize_path(product_root) != normalize_path(backlog_root)) {
                auto* sibling_index = mutation_indexes.for_root(product_root, false);
                const auto sibling_max = sibling_index
                    ? sibling_index->verified_allocation_maximum(product_root, prefix, type_code)
                    : std::nullopt;
                registered_max = std::max(registered_max, sibling_max
                    ? *sibling_max : CanonicalStore(product_root).get_max_id_number(prefix, type));
            }
        }
        shared_reservations->ensure_sequence_at_least(prefix, type_code, registered_max);
    }

    BacklogItem item;
    int reserved_number = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        int number = 0;
        bool existing_request = false;
        bool committed_request = false;
        std::string reserved_uid;
        {
            diagnostics::ScopedMutationSpan span("workitem.create_item.next_number", prefix + "-" + type_code);
            if (idempotency_key) {
                const auto reservation = recover_pending ? *request_reservation
                    : reservations.reserve_next_number_for_request(
                        prefix, type_code, agent, scoped_request_key, request_payload);
                number = reservation.number;
                existing_request = reservation.existing_request;
                committed_request = reservation.committed_request;
                reserved_uid = reservation.uid;
            } else {
                number = shared_reservations
                    ? shared_reservations->reserve_next_number(prefix, type_code, agent)
                    : index.get_next_number(prefix, type_code);
            }
            reserved_number = number;
            index.ensure_sequence_at_least(prefix, type_code, number);
        }
        {
            diagnostics::ScopedMutationSpan span("workitem.create_item.prepare");
            item = store.create(prefix, type, title, number, parent);
        }
        if (!item.file_path) {
            throw std::runtime_error("duplicate_item_id.path_missing: generated item has no target file path");
        }
        if (existing_request) {
            if (const auto existing = find_created_request(
                    request_roots, backlog_root, *idempotency_key,
                    request_payload, request_scan_budget, mutation_indexes, item.id,
                    reserved_uid.empty() ? std::nullopt
                                         : std::optional<std::string>{reserved_uid})) {
                if (reserved_uid.empty()) {
                    throw std::runtime_error(
                        "item_create.reservation_uid_unbound: canonical marker cannot prove the reserved request UID");
                }
                return replay_result(*existing, reserved_number);
            }
            if (committed_request) {
                throw std::runtime_error(
                    "item_create.request_committed_item_missing: preserve the reserved ID and recover the original canonical UID before retrying");
            }
            // The process-scoped request lock proves no previous creator remains
            // active. Recover its durable reservation without allocating a new ID.
        }

        diagnostics::ScopedMutationSpan span("workitem.create_item.collision_check", item.id);
        std::vector<std::filesystem::path> existing_paths;
        for (const auto& root : request_roots) {
            auto* mutation_index = mutation_indexes.for_root(
                root, normalize_path(root) == normalize_path(backlog_root));
            const auto indexed_paths = mutation_index
                ? mutation_index->verified_mutation_paths(root, item.id)
                : std::nullopt;
            const auto matches = indexed_paths ? *indexed_paths
                : CanonicalStore(root).find_item_paths_by_id(item.id);
            existing_paths.insert(existing_paths.end(), matches.begin(), matches.end());
        }
        std::error_code exists_error;
        const bool path_exists = std::filesystem::exists(*item.file_path, exists_error);
        if (existing_paths.empty() && !path_exists) {
            break;
        }
        if (attempt == 0 && !idempotency_key) {
            const int canonical_max = store.get_max_id_number(prefix, type);
            index.ensure_sequence_at_least(prefix, type_code, canonical_max);
            if (shared_reservations) {
                shared_reservations->ensure_sequence_at_least(prefix, type_code, canonical_max);
            }
            continue;
        }
        if (!existing_paths.empty()) {
            throw std::runtime_error(
                "duplicate_item_id.allocation_collision: allocated item id " + item.id +
                " already exists in active product root at " +
                diagnostic_path_list(existing_paths, backlog_root) +
                "; repair/remap the existing item by UID before retrying");
        }
        throw std::runtime_error(
            "duplicate_item_id.path_collision: generated item path already exists: " +
            path_for_diagnostic(*item.file_path, backlog_root));
    }
    if (idempotency_key) {
        item.uid = shared_reservations
            ? shared_reservations->bind_request_uid(
                prefix, type_code, scoped_request_key, reserved_number, item.uid)
            : index.bind_request_uid(
                prefix, type_code, scoped_request_key, reserved_number, item.uid);
    }
    populate_creation_metadata(item);
    
    // 3. Render content using templates
    std::string content;
    {
        diagnostics::ScopedMutationSpan span("workitem.create_item.render_template", item.id);
        content = TemplateOps::render_item_body(item, agent, "Created item; " + duplicate_admission_worklog(normalized_duplicate_admission));
    }
    
    // 4. Calculate path and write file
    // Note: CanonicalStore should have a way to calculate path without internal knowledge
    // For now we'll use a hack or implement it in store.
    std::filesystem::path item_path = *item.file_path;
    if (!is_inside_root(item_path, backlog_root)) {
        throw std::runtime_error("item_create.target_path_escape: generated item path escaped active product root");
    }
    if (parent_identity) {
        diagnostics::ScopedMutationSpan span("workitem.create_item.revalidate_parent", parent_identity->id);
        const auto indexed_paths = index.verified_mutation_paths(backlog_root, parent_identity->id);
        BacklogItem live_parent;
        if (idempotency_key && !indexed_paths) {
            CreateParentMetadata fresh_metadata{*parent_root_identity, {}};
            visit_create_request_metadata(backlog_root, request_scan_budget, [&](BacklogItem candidate) {
                if (candidate.id == parent_identity->id || candidate.uid == parent_identity->id) {
                    fresh_metadata.items.push_back(std::move(candidate));
                }
            });
            const auto candidate = fresh_metadata.resolve_parent(backlog_root, parent_identity->id);
            live_parent = fresh_metadata.read_live_parent(store, backlog_root, candidate);
        } else {
            live_parent = resolve_parent_by_identity(
                store, backlog_root, parent_identity->id, false, "",
                indexed_paths ? &*indexed_paths : nullptr);
        }
        if (live_parent.uid != parent_identity->uid ||
            live_parent.file_path != parent_identity->file_path ||
            live_parent.type != parent_identity->type ||
            live_parent.parent != parent_identity->parent) {
            throw std::runtime_error(
                "hierarchy.parent_identity_changed: parent changed during item create admission");
        }
    }
    if (parent_root_identity &&
        CreateParentMetadata::resolve_root(backlog_root) != *parent_root_identity) {
        throw std::runtime_error("item_create.request_root_changed");
    }
    {
        diagnostics::ScopedMutationSpan span("workitem.create_item.write_file", item.id);
        store.write_new_materialized(item_path, content);
    }
    if (shared_reservations) {
        shared_reservations->commit_reservation(prefix, type_code, reserved_number);
    } else if (idempotency_key) {
        index.commit_reservation(prefix, type_code, reserved_number);
    }
    {
        diagnostics::ScopedMutationSpan span("workitem.create_item.duplicate_admission_receipt", item.id);
        write_duplicate_admission_receipt(
            backlog_root, item, normalized_duplicate_admission, idempotency_key);
    }
    
    // 5. Update index
    item.file_path = item_path;
    {
        diagnostics::ScopedMutationSpan span("workitem.create_item.index_item", item.id);
        index.index_item(item);
    }

    const auto confirmed = store.read(item_path);
    if (confirmed.id != item.id || confirmed.uid != item.uid ||
        confirmed.type != item.type || confirmed.parent != item.parent) {
        throw std::runtime_error("item_create.read_after_write_mismatch");
    }
    return {item.id, item.uid, item_path, type, true, true, true, false};
}

BacklogItem WorkitemOps::transition_state_action(
    const std::filesystem::path& backlog_root,
    const std::string& item_ref,
    StateAction action,
    std::optional<std::string> agent,
    std::optional<std::string> message,
    std::optional<std::string> model,
    BacklogIndex* index
) {
    diagnostics::ScopedMutationSpan total_span("workitem.transition_state_action.total", item_ref);
    CanonicalStore store(backlog_root);
    BacklogItem item;
    {
        diagnostics::ScopedMutationSpan span("workitem.transition_state_action.resolve_item", item_ref);
        item = resolve_item_or_throw(store, backlog_root, item_ref, index);
    }

    if (action == StateAction::Start) {
        diagnostics::ScopedMutationSpan span("workitem.transition_state_action.ready_validation", item.id);
        validate_ready_or_throw(item);
    }

    {
        diagnostics::ScopedMutationSpan span("workitem.transition_state_action.transition", item.id);
        StateMachine::transition(item, action, agent, message, model);
    }
    {
        diagnostics::ScopedMutationSpan span("workitem.transition_state_action.write_item", item.id);
        store.write(item);
    }
    if (index != nullptr) {
        diagnostics::ScopedMutationSpan span("workitem.transition_state_action.index_item", item.id);
        index->index_item(item);
    }
    return item;
}

UpdateStateResult WorkitemOps::update_state(
    BacklogIndex& index,
    const std::filesystem::path& backlog_root,
    const std::string& item_ref,
    ItemState new_state,
    const std::string& agent,
    std::optional<std::string> message,
    std::optional<std::string> duplicate_of,
    bool force,
    bool sync_parent
) {
    diagnostics::ScopedMutationSpan total_span("workitem.update_state.total", item_ref);
    CanonicalStore store(backlog_root);
    BacklogItem item;
    {
        diagnostics::ScopedMutationSpan span("workitem.update_state.resolve_item", item_ref);
        item = resolve_item_or_throw(store, backlog_root, item_ref, &index);
    }
    if (!item.file_path) {
        throw std::runtime_error("Resolved item has no file path: " + item_ref);
    }
    
    ItemState old_state = item.state;
    if (old_state == new_state) {
        return {item.id, old_state, new_state, false, false, {}};
    }

    StateAction action;
    switch (new_state) {
        case ItemState::Proposed: action = StateAction::Propose; break;
        case ItemState::Planned: // Fallthrough
        case ItemState::Ready: action = StateAction::Ready; break;
        case ItemState::InProgress:
            action = old_state == ItemState::Review ? StateAction::Reopen : StateAction::Start;
            break;
        case ItemState::Review: action = StateAction::Review; break;
        case ItemState::Done: action = StateAction::Done; break;
        case ItemState::Blocked: action = StateAction::Block; break;
        case ItemState::Dropped: action = StateAction::Drop; break;
        case ItemState::Duplicate: action = StateAction::Duplicate; break;
        case ItemState::New:
            throw std::runtime_error("Cannot update item state to New");
    }

    if (new_state == ItemState::Duplicate) {
        if (!duplicate_of || trim_text(*duplicate_of).empty()) {
            throw std::runtime_error("Transition to Duplicate requires --duplicate-of <canonical-item-ref>");
        }
        const BacklogItem canonical_item = resolve_item_or_throw(
            store, backlog_root, trim_text(*duplicate_of), &index);
        if (canonical_item.id == item.id || canonical_item.uid == item.uid) {
            throw std::runtime_error("Duplicate item cannot point duplicate_of at itself: " + item.id);
        }
        item.duplicate_of = canonical_item.id;
    } else if (duplicate_of && !trim_text(*duplicate_of).empty()) {
        throw std::runtime_error("--duplicate-of is only valid when transitioning to Duplicate");
    }

    std::vector<std::string> intent_diagnostics;
    {
        diagnostics::ScopedMutationSpan span("workitem.update_state.intent_diagnostics", item.id);
        BacklogItem diagnostic_item = item;
        if (message && !trim_text(*message).empty()) {
            diagnostic_item.worklog.push_back(*message);
        }
        intent_diagnostics = intent_transition_diagnostics(
            store, backlog_root, index, diagnostic_item, old_state, new_state);
    }

    // 3. Ready Gate Validation
    if (new_state == ItemState::InProgress && !force) {
        diagnostics::ScopedMutationSpan span("workitem.update_state.ready_validation", item.id);
        validate_ready_or_throw(item);

        // Check parent
        if (item.parent) {
            BacklogItem parent_item = resolve_parent_item(index, store, backlog_root, *item.parent);
            auto [p_ready, p_gaps] = Validator::is_ready(parent_item);
            if (!p_ready) {
                std::string p_gap_msg;
                for (const auto& g : p_gaps) p_gap_msg += (p_gap_msg.empty() ? "" : ", ") + g;
                throw std::runtime_error("Parent item " + parent_item.id + " is not Ready. Missing fields: " + p_gap_msg);
            }
        }
    }

    // 4. Auto-assign owner
    if (new_state == ItemState::InProgress) {
        if (!item.owner || item.owner->empty() || *item.owner == "null") {
            item.owner = agent;
        }
    }
    
    std::string final_msg = message.value_or("State update: " + to_string(old_state) + " -> " + to_string(new_state));
    if (action == StateAction::Start) {
        final_msg += force ? " [Ready gate bypassed via --force]" : " [Ready gate validated]";
    }
    if (new_state == ItemState::Duplicate && item.duplicate_of) {
        final_msg += " [duplicate_of=" + *item.duplicate_of + "]";
    }

    // 6. Transition via StateMachine
    {
        diagnostics::ScopedMutationSpan span("workitem.update_state.transition", item.id);
        if (action == StateAction::Reopen) {
            std::optional<std::string> reopen_message = message;
            if (message && !trim_text(*message).empty()) {
                reopen_message = *message +
                    (force ? " [Ready gate bypassed via --force]" : " [Ready gate validated]");
            }
            StateMachine::transition(item, action, agent, reopen_message);
        } else {
            StateMachine::transition(item, action, agent, final_msg);
        }
    }
    
    // 7. Parent sync logic
    bool parent_synced = false;
    if (sync_parent && item.parent) {
        diagnostics::ScopedMutationSpan span("workitem.update_state.parent_sync", item.id);
        BacklogItem parent_item = resolve_parent_item(index, store, backlog_root, *item.parent);
        ItemState parent_next_state = parent_item.state;

        if (new_state == ItemState::InProgress || new_state == ItemState::Review || new_state == ItemState::Blocked) {
            // If child is active, parent should be InProgress (if it was less than that)
            if (parent_item.state < ItemState::InProgress) {
                parent_next_state = ItemState::InProgress;
            }
        } else if (new_state == ItemState::Done) {
            // Parent synchronization is forward-only. Child completion does not
            // automatically complete the parent because sibling readiness and
            // acceptance ownership require an explicit parent transition.
        }

        if (parent_next_state != parent_item.state) {
            StateMachine::transition(parent_item, StateAction::Start, agent,
                "Auto parent sync: child " + item.id + " -> " + to_string(new_state) + "; parent -> InProgress");
            store.write(parent_item);
            index.index_item(parent_item);
            parent_synced = true;
        }
    }

    // 8. Write back
    {
        diagnostics::ScopedMutationSpan span("workitem.update_state.write_item", item.id);
        store.write(item);
    }

    // 9. Update index
    {
        diagnostics::ScopedMutationSpan span("workitem.update_state.index_item", item.id);
        index.index_item(item);
    }
    
    return {item.id, old_state, new_state, true, parent_synced, intent_diagnostics};
}

TrashItemResult WorkitemOps::trash_item(
    BacklogIndex& index,
    const std::filesystem::path& backlog_root,
    const std::string& item_ref,
    const std::string& agent,
    std::optional<std::string> reason
) {
    CanonicalStore store(backlog_root);
    BacklogItem item = resolve_item_or_throw(store, backlog_root, item_ref, &index);
    if (!item.file_path) {
        throw std::runtime_error("Resolved item has no file path: " + item_ref);
    }

    std::filesystem::path source_path = *item.file_path;

    // 2. Calculate trash path
    // Get YYYY-MM-DD
    auto now = std::chrono::system_clock::now();
    auto in_time_t = std::chrono::system_clock::to_time_t(now);
    std::stringstream ss;
    ss << std::put_time(std::localtime(&in_time_t), "%Y%m%d");
    std::string stamp = ss.str();
    
    // Calculate relative path from product_root
    std::filesystem::path rel_path = std::filesystem::relative(source_path, backlog_root);
    std::filesystem::path trashed_path = backlog_root / "_trash" / stamp / rel_path;
    
    // 3. Update worklog before moving
    StateMachine::record_worklog(item, agent, "Trashed item: " + reason.value_or("duplicate or obsolete"));
    store.write(item);
    index.index_item(item);
    
    // 4. Move file
    store.move_file(source_path, trashed_path);
    
    // 5. Remove from index (or update path if we still want to track it as trashed)
    // For now we'll remove it to be clean, or we could have a 'Trashed' state.
    // Moving it out of 'items/' removes it from the active item index.
    index.remove_item(item.id);
    
    return {item_ref, source_path, trashed_path, "trashed", reason};
}

void WorkitemOps::remap_parent(
    BacklogIndex& index,
    const std::filesystem::path& backlog_root,
    const std::string& item_ref,
    const std::string& new_parent_ref,
    const std::string& agent
) {
    diagnostics::ScopedMutationSpan total_span("workitem.remap_parent.total", item_ref);
    CanonicalStore store(backlog_root);
    BacklogItem item;
    {
        diagnostics::ScopedMutationSpan span("workitem.remap_parent.resolve_item", item_ref);
        item = resolve_item_or_throw(store, backlog_root, item_ref, &index);
    }

    // 2. Resolve parent
    if (is_empty_parent_ref(new_parent_ref)) {
        item.parent = std::nullopt;
    } else {
        diagnostics::ScopedMutationSpan span("workitem.remap_parent.resolve_parent", new_parent_ref);
        BacklogItem parent_item = resolve_item_or_throw(store, backlog_root, new_parent_ref, &index);
        validate_parent_relationship([&](const std::string& ref) {
            return resolve_item_or_throw(store, backlog_root, ref, &index);
        }, item, parent_item);
        item.parent = parent_item.id;
    }

    // 3. Mark update and write
    StateMachine::record_worklog(item, agent, "Remapped parent to: " + item.parent.value_or("none"));
    {
        diagnostics::ScopedMutationSpan span("workitem.remap_parent.write_item", item.id);
        store.write(item);
    }
    
    // 4. Update index
    {
        diagnostics::ScopedMutationSpan span("workitem.remap_parent.index_item", item.id);
        index.index_item(item);
    }
}

DecisionWritebackResult WorkitemOps::add_decision_writeback(
    BacklogIndex& index,
    const std::filesystem::path& backlog_root,
    const std::string& item_ref,
    const std::string& decision,
    const std::string& agent,
    std::optional<std::string> source
) {
    CanonicalStore store(backlog_root);
    BacklogItem item = resolve_item_or_throw(store, backlog_root, item_ref, &index);
    if (!item.file_path) {
        throw std::runtime_error("Resolved item has no file path: " + item_ref);
    }
    
    // 2. Add decision
    std::string decision_text = decision;
    if (source) {
        decision_text += " (source: " + *source + ")";
    }
    
    // Check for duplicates
    bool exists = false;
    for (const auto& d : item.decisions) {
        if (d == decision_text) {
            exists = true;
            break;
        }
    }
    
    if (!exists) {
        item.decisions.push_back(decision_text);
    }
    
    // 3. Record worklog
    StateMachine::record_worklog(item, agent, "Decision write-back added: " + decision_text);
    
    // 4. Write back
    store.write(item);
    index.index_item(item);
    
    return {item.id, *item.file_path, !exists, true};
}

RemapIdResult WorkitemOps::remap_id(
    BacklogIndex& index,
    const std::filesystem::path& backlog_root,
    const std::string& item_ref,
    const std::string& new_id,
    const std::string& agent
) {
    CanonicalStore store(backlog_root);
    BacklogItem item = resolve_item_or_throw(store, backlog_root, item_ref, &index);
    if (!item.file_path) {
        throw std::runtime_error("Resolved item has no file path: " + item_ref);
    }
    validate_remap_target_id(store, item, new_id, backlog_root);

    std::filesystem::path old_path = *item.file_path;
    std::string old_id = item.id;
    const auto old_id_paths = store.find_item_paths_by_id(old_id);
    const bool duplicate_source_id = old_id_paths.size() > 1;
    
    // 2. Calculate new path
    std::string filename = old_path.filename().string();
    size_t underscore_pos = filename.find('_');
    std::string tail = (underscore_pos != std::string::npos) ? filename.substr(underscore_pos) : ".md";
    std::filesystem::path new_path = old_path.parent_path() / (new_id + tail);
    const auto old_index_path = old_path.parent_path() / (old_path.stem().string() + ".index.md");
    const auto new_index_path = new_path.parent_path() / (new_path.stem().string() + ".index.md");
    const bool has_adjacent_index = std::filesystem::exists(old_index_path);
    std::error_code exists_error;
    if (old_path != new_path && std::filesystem::exists(new_path, exists_error)) {
        throw std::runtime_error(
            "duplicate_item_id.remap_path_collision: target item path already exists: " +
            path_for_diagnostic(new_path, backlog_root));
    }
    if (has_adjacent_index && old_index_path != new_index_path &&
        std::filesystem::exists(new_index_path, exists_error)) {
        throw std::runtime_error(
            "duplicate_item_id.remap_index_path_collision: target adjacent index path already exists: " +
            path_for_diagnostic(new_index_path, backlog_root));
    }
    
    // 3. Update ID in item and add worklog
    item.id = new_id;
    StateMachine::record_worklog(item, agent, "Remapped ID: " + old_id + " -> " + new_id);
    
    // 4. Rename file
    if (old_path != new_path) {
        std::filesystem::create_directories(new_path.parent_path());
        std::filesystem::rename(old_path, new_path);
    }
    if (has_adjacent_index && old_index_path != new_index_path) {
        std::filesystem::rename(old_index_path, new_index_path);
    }
    
    // 5. Write back with new ID
    item.file_path = new_path;
    store.write(item);
    
    // 6. Global search and replace in the product root
    int updated_files = 1;
    
    if (!duplicate_source_id) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(backlog_root)) {
            if (entry.is_regular_file() && entry.path().extension() == ".md") {
                if (entry.path() == new_path) continue;
            
                std::ifstream ifs(entry.path());
                std::string content((std::istreambuf_iterator<char>(ifs)), (std::istreambuf_iterator<char>()));
                ifs.close();
            
                size_t pos = 0;
                bool changed = false;
                while ((pos = content.find(old_id, pos)) != std::string::npos) {
                    bool boundary_before = (pos == 0 || (!std::isalnum(content[pos - 1]) && content[pos - 1] != '-'));
                    bool boundary_after = (pos + old_id.length() == content.length() || (!std::isalnum(content[pos + old_id.length()]) && content[pos + old_id.length()] != '-'));
                
                    if (boundary_before && boundary_after) {
                        content.replace(pos, old_id.length(), new_id);
                        pos += new_id.length();
                        changed = true;
                    } else {
                        pos += old_id.length();
                    }
                }
            
                if (changed) {
                    std::ofstream ofs(entry.path());
                    ofs << content;
                    ofs.close();
                    updated_files++;
                }
            }
        }
    }
    
    // 7. Update index
    if (!duplicate_source_id) {
        index.remove_item(old_id);
    } else {
        for (const auto& peer_path : old_id_paths) {
            if (peer_path == old_path) continue;
            try {
                index.index_item(store.read(peer_path));
            } catch (...) {
                // Canonical files remain authoritative; a later index refresh
                // can repair a peer that became unreadable independently.
            }
        }
    }
    index.index_item(item);
    
    return {old_id, new_id, old_path, new_path, updated_files};
}

namespace {

IntentStackResult resolve_intent_stack_from_item(
    const CanonicalStore& store,
    const std::filesystem::path& backlog_root,
    BacklogItem current,
    int max_depth,
    BacklogIndex* index
) {
    max_depth = std::max(1, max_depth);
    IntentStackResult result;
    std::set<std::string> seen;
    std::set<std::string> evidence_refs;

    for (int depth = 0; depth < max_depth; ++depth) {
        const std::string identity = !current.uid.empty() ? current.uid : current.id;
        if (!seen.insert(identity).second) {
            result.warnings.push_back("Cycle detected at " + current.id + "; stopped parent-chain resolution");
            break;
        }

        result.chain.push_back({current, intent_stack_role_for_type(current.type), depth});
        for (const auto& ref : RefResolver::get_references(current)) {
            evidence_refs.insert(ref);
        }

        if (!current.parent || current.parent->empty() || *current.parent == "null" || *current.parent == "~") {
            break;
        }

        if (looks_like_path_ref(*current.parent)) {
            result.warnings.push_back("Parent ref for " + current.id + " is path-like and was not resolved: <redacted>");
            break;
        }

        try {
            current = resolve_item_or_throw(store, backlog_root, *current.parent, index);
        } catch (const std::exception& ex) {
            result.warnings.push_back("Parent ref for " + current.id + " could not be resolved: " + *current.parent + " (" + ex.what() + ")");
            break;
        }
    }

    if (static_cast<int>(result.chain.size()) >= max_depth) {
        const auto& tail = result.chain.back().item;
        if (tail.parent && !tail.parent->empty() && *tail.parent != "null" && *tail.parent != "~") {
            result.warnings.push_back("Parent-chain depth limit reached at " + tail.id);
        }
    }

    result.evidence_refs.assign(evidence_refs.begin(), evidence_refs.end());
    return result;
}

} // namespace

IntentStackResult WorkitemOps::resolve_intent_stack(
    const std::filesystem::path& backlog_root,
    const std::string& item_ref,
    int max_depth
) {
    if (looks_like_path_ref(item_ref)) {
        throw std::runtime_error("Intent stack item ref must be an item id or uid, not a path-like ref");
    }

    CanonicalStore store(backlog_root);
    return resolve_intent_stack_from_item(
        store, backlog_root, resolve_item_or_throw(store, backlog_root, item_ref, nullptr),
        max_depth, nullptr);
}

WorkOrderAdmissionResult WorkitemOps::evaluate_work_order_admission(
    const std::filesystem::path& backlog_root,
    const std::string& item_ref,
    std::optional<std::string> requested_intent,
    bool source_changing_hint
) {
    if (looks_like_path_ref(item_ref)) {
        throw std::runtime_error("Work-order admission item ref must be an item id or uid, not a path-like ref");
    }

    CanonicalStore store(backlog_root);
    RefResolver resolver(store);
    const auto item = resolver.resolve(item_ref);

    const std::string requested = requested_intent ? lower_copy(trim_text(*requested_intent)) : "";
    std::string effective = requested;
    if (effective.empty() && !is_parent_work_order_type(item.type) && item.work_intent && !trim_text(*item.work_intent).empty()) {
        effective = lower_copy(trim_text(*item.work_intent));
    }
    if (effective.empty() && is_implementation_work_order_type(item.type)) {
        effective = "implementation";
    }

    auto result = make_admission_result(item, requested, effective);

    if (is_parent_work_order_type(item.type)) {
        result.candidate_children = collect_work_order_candidate_children(store, item);
        if (requested.empty() || is_ambiguous_work_order_intent(requested)) {
            result.admitted = false;
            result.requires_explicit_intent = true;
            result.reason_code = "parent_explicit_intent_required";
            result.message = "Parent item work-order admission requires an explicit work_intent such as decomposition, planning, decision, docs_only, policy_contract, review_admission, or parent_reconciliation; missing, blank, and ambiguous intents are blocked.";
            return result;
        }

        if (requested == "parent_reconciliation" && source_changing_hint) {
            result.admitted = false;
            result.reason_code = "parent_reconciliation_source_changes_blocked";
            result.message = "Parent reconciliation is admitted only for evidence, worklog, or state-summary reconciliation; source implementation must be routed to executable child work.";
            return result;
        }

        if (is_source_changing_work_order_intent(requested) || source_changing_hint) {
            result.admitted = false;
            if (has_candidate_recommendation(result.candidate_children, "route_ready_child")) {
                result.reason_code = "parent_implementation_blocked_ready_child";
                result.message = "Parent implementation/source-changing dispatch is blocked; route the work to a Ready child item instead.";
            } else if (has_candidate_recommendation(result.candidate_children, "ready_gate_child")) {
                result.reason_code = "parent_implementation_blocked_ready_gate_child";
                result.message = "Parent implementation/source-changing dispatch is blocked; move a proposed child item through the Ready gate before execution.";
            } else if (!result.candidate_children.empty()) {
                result.reason_code = "parent_implementation_blocked_candidate_children";
                result.message = "Parent implementation/source-changing dispatch is blocked; review candidate child items and route executable work to a child.";
            } else {
                result.reason_code = "parent_implementation_blocked_decompose";
                result.message = "Parent implementation/source-changing dispatch is blocked and no child items exist; decompose the parent into executable child work before implementation.";
            }
            return result;
        }

        if (!is_allowed_parent_work_order_intent(requested)) {
            result.admitted = false;
            result.reason_code = "parent_intent_not_allowed";
            result.message = "Parent item intent is not admitted for work-order dispatch; use decomposition, planning, decision, docs_only, policy_contract, review_admission, or parent_reconciliation.";
            return result;
        }

        if (requested == "parent_reconciliation") {
            result.admitted = true;
            result.reason_code = "parent_reconciliation_allowed";
            result.message = "Parent reconciliation is admitted only for evidence, worklog, or state-summary reconciliation; source implementation remains blocked.";
        } else {
            result.admitted = true;
            result.reason_code = "parent_intent_allowed";
            result.message = "Parent item work-order admission is allowed for non-source-changing intent: " + requested + ".";
        }
        result.would_create_work_order = true;
        result.would_dispatch = true;
        return result;
    }

    if (is_ambiguous_work_order_intent(effective)) {
        result.admitted = false;
        result.requires_explicit_intent = true;
        result.reason_code = "explicit_intent_required";
        result.message = "Work-order admission requires an explicit non-ambiguous work_intent.";
        return result;
    }

    if (is_implementation_work_order_type(item.type)) {
        result.admitted = true;
        result.reason_code = "item_intent_allowed";
        result.message = "Work-order admission is allowed for executable item type " + to_string(item.type) + " with intent " + result.effective_intent + ".";
        result.would_create_work_order = true;
        result.would_dispatch = true;
        return result;
    }

    result.admitted = false;
    result.reason_code = "item_type_not_supported";
    result.message = "Work-order admission does not support this item type.";
    return result;
}

namespace {

class IncomingIdentityReader {
public:
    explicit IncomingIdentityReader(const IncomingIdentityOptions& options)
        : options_(options), deadline_(std::chrono::steady_clock::now() +
              std::chrono::milliseconds(options.timeout_ms)) {}

    void check_deadline() const {
        if (std::chrono::steady_clock::now() >= deadline_) {
            throw std::runtime_error("incoming_identity.inspection_timeout");
        }
    }

    std::string git(const std::filesystem::path& cwd,
                    std::vector<std::string> args, std::size_t cap) const {
        check_deadline();
        const auto operation = args.front();
        args.insert(args.begin(), {"--no-optional-locks", "--no-lazy-fetch", "--no-replace-objects", "--literal-pathspecs"});
        std::vector<const char*> argv;
        for (const auto& arg : args) argv.push_back(arg.c_str());
        const auto directory = cwd.string();
        KanoUnattendedProcessOptions process{};
        process.executable = "git";
        process.working_dir = directory.c_str();
        process.argv = argv.data();
        process.argv_count = argv.size();
        process.mode = KANO_PROCESS_MODE_CAPTURE;
        process.timeout_ms = static_cast<int>(std::max<std::int64_t>(1,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline_ - std::chrono::steady_clock::now()).count()));
        process.cleanup_timeout_ms = 1000;
        process.capture_limits = {cap, 4096};
        KanoUnattendedProcessResult result{};
        const bool completed = kano_process_run_unattended(&process, &result);
        const bool truncated = result.process.stdout_truncated || result.process.stderr_truncated;
        const int exit_code = result.process.exit_code;
        const std::string output(result.process.stdout_data ? result.process.stdout_data : "",
                                 result.process.stdout_size);
        kano_process_free_unattended_result(&result);
        if (!completed) throw std::runtime_error("incoming_identity.git_read_timeout_or_failure");
        if (truncated) throw std::runtime_error("incoming_identity.git_output_limit_exceeded");
        if (exit_code != 0) throw std::runtime_error("incoming_identity.git_read_failed: " + operation);
        return output;
    }

    void consume(std::size_t bytes) {
        check_deadline();
        if (bytes > options_.max_total_bytes - bytes_) {
            throw std::runtime_error("incoming_identity.total_byte_limit_exceeded");
        }
        bytes_ += bytes;
    }

private:
    const IncomingIdentityOptions& options_;
    std::chrono::steady_clock::time_point deadline_;
    std::size_t bytes_ = 0;
};

// The canonical item layout is shared with CanonicalStore: items/**/*.md,
// excluding adjacent .index.md views. Shared roots additionally have products.
std::optional<std::string> incoming_item_product(
    const std::filesystem::path& relative, const std::string& single_product
) {
    if (relative.is_absolute()) return std::nullopt;
    std::vector<std::string> parts;
    for (const auto& part : relative) {
        const auto value = part.generic_string();
        if (value == ".." || value == ".") return std::nullopt;
        parts.push_back(value);
    }
    if (relative.extension() != ".md" ||
        relative.filename().string().ends_with(".index.md")) return std::nullopt;
    if (parts.size() >= 2 && parts[0] == "items") return single_product;
    if (parts.size() >= 4 && parts[0] == "products" && parts[2] == "items") return parts[1];
    return std::nullopt;
}

IncomingItemIdentity incoming_identity(const BacklogItem& item, const std::string& side,
    const std::string& product, const std::string& path) {
    const auto id = RefParser::parse_display_id(item.id);
    const auto parsed_uid = RefParser::parse_uuid(item.uid);
    if (!id || id->raw != item.id || !parsed_uid || parsed_uid->raw != item.uid) {
        throw std::runtime_error("incoming_identity.invalid_item_identity: " + side + ":" + path);
    }
    auto uid = item.uid;
    std::transform(uid.begin(), uid.end(), uid.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return {side, item.id, uid, product, path};
}

} // namespace

IncomingIdentityReport WorkitemOps::inspect_incoming_identities(const IncomingIdentityOptions& options) {
    if (options.incoming_ref.empty()) {
        throw std::runtime_error("incoming_identity.incoming_ref_required");
    }
    if (options.incoming_ref.size() > 1024 || options.incoming_ref.front() == '-' ||
        options.incoming_ref.find('\0') != std::string::npos ||
        options.max_items == 0 || options.max_items > 65536 ||
        options.max_tree_entries == 0 || options.max_tree_entries > 262144 ||
        options.max_item_bytes == 0 || options.max_item_bytes > 16 * 1024 * 1024 ||
        options.max_total_bytes == 0 || options.max_total_bytes > 256 * 1024 * 1024 ||
        options.timeout_ms <= 0 || options.timeout_ms > 120000) {
        throw std::runtime_error("incoming_identity.invalid_ref_or_scan_limits");
    }
    const auto root = normalize_path(options.backlog_root);
    if (!std::filesystem::is_directory(root)) {
        throw std::runtime_error("incoming_identity.canonical_root_missing");
    }
    IncomingIdentityReader reader(options);
    const auto repo = normalize_path(std::filesystem::path(trim_text(reader.git(root,
        {"rev-parse", "--show-toplevel"}, 8192))));
    const auto root_relative = root.lexically_relative(repo);
    if (root_relative.empty() || root_relative.is_absolute() ||
        root_relative.generic_string().starts_with("..")) {
        throw std::runtime_error("incoming_identity.canonical_root_outside_repository");
    }
    IncomingIdentityReport report;
    report.incoming_ref = options.incoming_ref;
    try {
        report.incoming_tree = trim_text(reader.git(repo,
            {"rev-parse", "--verify", "--end-of-options", options.incoming_ref + "^{tree}"}, 256));
    } catch (const std::exception& error) {
        throw std::runtime_error("incoming_identity.invalid_incoming_ref: " + std::string(error.what()));
    }
    if ((report.incoming_tree.size() != 40 && report.incoming_tree.size() != 64) ||
        !std::all_of(report.incoming_tree.begin(), report.incoming_tree.end(), [](unsigned char c) {
            return std::isxdigit(c) != 0;
        })) throw std::runtime_error("incoming_identity.invalid_incoming_tree");

    std::map<std::string, std::vector<IncomingItemIdentity>> by_id;
    std::size_t current_entries = 0;
    const auto single_product = options.single_product.empty() ? root.filename().string() : options.single_product;
    auto scan_product = [&](const std::filesystem::path& product_root, const std::string& product) {
        const auto items = product_root / "items";
        if (!std::filesystem::exists(items)) return;
        if (std::filesystem::is_symlink(items)) {
            throw std::runtime_error("incoming_identity.symlink_item_root: " + items.string());
        }
        CanonicalStore store(product_root);
        for (const auto& entry : std::filesystem::recursive_directory_iterator(items)) {
            reader.check_deadline();
            if (++current_entries > options.max_tree_entries) {
                throw std::runtime_error("incoming_identity.current_entry_limit_exceeded");
            }
            if (entry.is_symlink()) {
                throw std::runtime_error("incoming_identity.symlink_item_path: " + entry.path().string());
            }
            const auto relative = entry.path().lexically_relative(root);
            if (!entry.is_regular_file() || !incoming_item_product(relative, single_product)) continue;
            if (++report.current_items > options.max_items) {
                throw std::runtime_error("incoming_identity.current_item_limit_exceeded");
            }
            if (entry.file_size() > options.max_item_bytes) {
                throw std::runtime_error("incoming_identity.item_byte_limit_exceeded: " + relative.generic_string());
            }
            std::size_t bytes = 0;
            const auto item = store.read_metadata_bounded(entry.path(), options.max_item_bytes, &bytes);
            reader.consume(bytes);
            const auto path = entry.path().lexically_relative(repo).generic_string();
            by_id[item.id].push_back(incoming_identity(item, "current", product, path));
        }
    };
    scan_product(root, single_product);
    if (std::filesystem::exists(root / "products")) {
        if (std::filesystem::is_symlink(root / "products")) {
            throw std::runtime_error("incoming_identity.symlink_products_root");
        }
        for (const auto& product : std::filesystem::directory_iterator(root / "products")) {
            reader.check_deadline();
            if (++current_entries > options.max_tree_entries) {
                throw std::runtime_error("incoming_identity.current_entry_limit_exceeded");
            }
            if (product.is_symlink()) throw std::runtime_error("incoming_identity.symlink_product_root");
            if (product.is_directory()) scan_product(product.path(), product.path().filename().string());
        }
    }
    const auto listing = reader.git(repo, {"ls-tree", "-r", "-z", "-l", "--full-tree",
        report.incoming_tree, "--", root_relative.generic_string()},
        std::min(options.max_total_bytes, options.max_tree_entries * std::size_t{1024}));
    reader.consume(listing.size());
    std::size_t incoming_entries = 0;
    for (std::size_t begin = 0; begin < listing.size();) {
        reader.check_deadline();
        if (++incoming_entries > options.max_tree_entries) {
            throw std::runtime_error("incoming_identity.incoming_entry_limit_exceeded");
        }
        const auto end = listing.find('\0', begin);
        const auto tab = listing.find('\t', begin);
        if (end == std::string::npos || tab == std::string::npos || tab >= end) {
            throw std::runtime_error("incoming_identity.invalid_tree_listing");
        }
        const auto header = listing.substr(begin, tab - begin);
        const auto path = listing.substr(tab + 1, end - tab - 1);
        begin = end + 1;
        const auto relative = std::filesystem::path(path).lexically_relative(root_relative);
        const auto product = incoming_item_product(relative, single_product);
        if (!product) continue;
        std::istringstream metadata(header);
        std::string mode, type, oid, size_text;
        metadata >> mode >> type >> oid >> size_text;
        if (type != "blob" || (mode != "100644" && mode != "100755")) {
            throw std::runtime_error("incoming_identity.nonregular_incoming_item: " + path);
        }
        std::size_t size = 0;
        try { size = std::stoull(size_text); }
        catch (...) { throw std::runtime_error("incoming_identity.invalid_blob_size: " + path); }
        if (size > options.max_item_bytes) {
            throw std::runtime_error("incoming_identity.item_byte_limit_exceeded: " + path);
        }
        if (++report.incoming_items > options.max_items) {
            throw std::runtime_error("incoming_identity.incoming_item_limit_exceeded");
        }
        reader.consume(size);
        const auto blob = reader.git(repo, {"cat-file", "blob", oid}, options.max_item_bytes);
        if (blob.size() != size) throw std::runtime_error("incoming_identity.blob_size_mismatch: " + path);
        const auto item = CanonicalStore::parse_metadata(path, blob, options.max_item_bytes);
        by_id[item.id].push_back(incoming_identity(item, "incoming", *product, path));
    }
    for (auto& [id, identities] : by_id) {
        std::set<std::string> uids;
        bool current = false, incoming = false;
        for (const auto& identity : identities) {
            uids.insert(identity.uid);
            current |= identity.side == "current";
            incoming |= identity.side == "incoming";
        }
        if (uids.size() > 1) {
            std::sort(identities.begin(), identities.end(), [](const auto& a, const auto& b) {
                return std::tie(a.side, a.product, a.path, a.uid) < std::tie(b.side, b.product, b.path, b.uid);
            });
            report.collisions.push_back({id, std::move(identities)});
        } else if (current && incoming) {
            ++report.same_uid_pairs;
        }
    }
    reader.check_deadline();
    return report;
}

std::string IncomingIdentityReport::to_json() const {
    Json::Value result(Json::objectValue);
    result["schema"] = "kob.incoming-identities.v1";
    result["status"] = admitted() ? "admitted" : "rejected_identity_collision";
    result["admitted"] = admitted();
    result["read_only"] = true;
    result["incoming_ref"] = incoming_ref;
    result["incoming_tree"] = incoming_tree;
    result["current_items"] = Json::UInt64(current_items);
    result["incoming_items"] = Json::UInt64(incoming_items);
    result["same_uid_pairs"] = Json::UInt64(same_uid_pairs);
    result["same_uid_disposition"] = "ordinary_content_or_path_drift";
    result["incoming_uncommitted_items_included"] = false;
    result["remote_freshness_verified"] = false;
    result["repair_guidance"] = "Human review required. Select the intended item by immutable UID; preview workitem remap-id <UID> --to <new-ID> --agent <agent> --product <product>. Do not automatically apply repair or rewrite ambiguous backlinks; preserve append-only Worklogs and rerun inspection against the selected updated tree.";
    result["collisions"] = Json::Value(Json::arrayValue);
    for (const auto& collision : collisions) {
        Json::Value entry(Json::objectValue);
        entry["id"] = collision.id;
        entry["identities"] = Json::Value(Json::arrayValue);
        for (const auto& identity : collision.identities) {
            Json::Value value(Json::objectValue);
            value["side"] = identity.side;
            value["id"] = identity.id;
            value["uid"] = identity.uid;
            value["product"] = identity.product;
            value["path"] = identity.path;
            entry["identities"].append(value);
        }
        result["collisions"].append(entry);
    }
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "  ";
    return Json::writeString(writer, result);
}

} // namespace kano::backlog_ops
