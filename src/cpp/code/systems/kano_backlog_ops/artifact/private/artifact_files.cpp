#include "artifact_store.hpp"

#include <sqlite3.h>
#include <algorithm>
#include <cctype>
#include <memory>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace kano::backlog_ops::artifact {

bool token(std::string_view value) {
    return !value.empty() && value.size() <= 128 && value.front() != '.' && value.back() != '.' &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return (ch < 128 && std::isalnum(ch)) || ch == '-' || ch == '_' || ch == '.';
        });
}

bool safe_filename(std::string_view name) {
    if (name.empty() || name.size() > 180 || name.front() == '.' || name.front() == ' ' ||
        name.back() == ' ' || name.back() == '.' ||
        name.find_first_of("/\\:*?\"<>|") != name.npos ||
        std::any_of(name.begin(), name.end(), [](unsigned char ch) { return ch < 32 || ch >= 127; })) {
        return false;
    }
    std::string stem(name.substr(0, name.find('.')));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    for (auto& ch : stem) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return stem != "CON" && stem != "PRN" && stem != "AUX" && stem != "NUL" &&
           stem != "CONIN$" && stem != "CONOUT$" &&
           !(stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) &&
             std::isdigit(static_cast<unsigned char>(stem[3])));
}

bool digest(std::string_view value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == value.npos;
}

Value parse_object(const std::string& bytes, const char* code) {
    Json::CharReaderBuilder builder;
    Json::CharReaderBuilder::strictMode(&builder.settings_);
    builder["stackLimit"] = 32;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Value value;
    try {
        if (reader->parse(bytes.data(), bytes.data() + bytes.size(), &value, nullptr) &&
            value.isObject()) return value;
    } catch (const Json::Exception&) {
        // Never reflect parser input into a provider response.
    }
    throw Failure(code, "Expected a bounded JSON object with unique keys.");
}

std::string encode(const Value& value) {
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    builder["commentStyle"] = "None";
    return Json::writeString(builder, value);
}

namespace {

void safe(bool ok) {
    require(ok, "unsafe_path", "Expected a path without traversal, links or special files.");
}

void io(bool ok) {
    require(ok, "storage_error", "Could not complete bounded artifact I/O.");
}

#ifdef _WIN32
struct Close {
    void operator()(HANDLE file) const { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
};
using Handle = std::unique_ptr<void, Close>;

// Hold the destination and its ancestors without delete sharing for the entire
// write. A junction must not redirect the eventual rename.
struct Directory {
    std::vector<Handle> handles;
    explicit Directory(const fs::path& path) {
        auto current = path.root_path();
        for (const auto& part : path.relative_path()) {
            if (part.empty() || part == ".") continue;
            current /= part;
            handles.emplace_back(CreateFileW(current.c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            BY_HANDLE_FILE_INFORMATION info{};
            safe(GetFileInformationByHandle(handles.back().get(), &info) &&
                 (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                 !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT));
        }
    }
};
#else
struct Descriptor {
    int fd;
    explicit Descriptor(int value) : fd(value) {}
    Descriptor(const Descriptor&) = delete;
    ~Descriptor() { if (fd >= 0) close(fd); }
};

struct Directory : Descriptor {
    explicit Directory(const fs::path& path) : Descriptor(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
        for (const auto& part : path.relative_path()) {
            if (part.empty() || part == ".") continue;
            const auto next = openat(fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            safe(next >= 0);
            close(fd);
            fd = next;
        }
    }
};
#endif

} // namespace

void check_path(const fs::path& path) {
    safe(path.is_absolute() && path != path.root_path());
    fs::path current = path.root_path();
#ifdef _WIN32
    safe(path.root_name().native().size() == 2);
#endif
    for (const auto& part : path.relative_path()) {
        safe(part != "..");
        if (part == "." || part.empty()) continue;
        current /= part;
#ifdef _WIN32
        const auto& name = part.native();
        safe(name.find(L':') == name.npos && name.back() != L'.' && name.back() != L' ');
        const auto attr = GetFileAttributesW(current.c_str());
        safe(attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_REPARSE_POINT));
#else
        safe(!fs::is_symlink(fs::symlink_status(current)));
#endif
    }
}

void ensure_directory(const fs::path& path) {
    check_path(path);
    fs::create_directories(path);
    check_path(path);
    safe(fs::is_directory(path));
}

std::string read_file(const fs::path& path, std::size_t limit) {
    check_path(path);
    const Directory directory(path.parent_path());
    require(fs::is_regular_file(path), "payload_missing", "Controlled file is unavailable locally.");
#ifdef _WIN32
    Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    io(GetFileInformationByHandle(file.get(), &info));
    safe(info.nNumberOfLinks == 1 && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
         GetFileType(file.get()) == FILE_TYPE_DISK);
    const auto size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
#else
    Descriptor file(openat(directory.fd, path.filename().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    struct stat info{};
    safe(file.fd >= 0 && fstat(file.fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_nlink == 1);
    const auto size = static_cast<std::uint64_t>(info.st_size);
#endif
    require(size <= limit, "size_limit", "Artifact exceeds its byte limit.");
    std::string bytes(static_cast<std::size_t>(size), '\0');
#ifdef _WIN32
    DWORD count = 0;
    io(ReadFile(file.get(), bytes.data(), static_cast<DWORD>(size), &count, nullptr) && count == size);
#else
    for (std::size_t offset = 0; offset < size;) {
        const auto count = read(file.fd, bytes.data() + offset, size - offset);
        io(count > 0);
        offset += static_cast<std::size_t>(count);
    }
    char extra;
    io(read(file.fd, &extra, 1) == 0);
#endif
    return bytes;
}

void write_new(const fs::path& directory, const std::string& filename, const std::string& bytes) {
    safe(safe_filename(filename) || filename == ".gitignore");
    const auto destination = directory / filename;
    check_path(destination);
    const Directory anchor(directory);
    require(!fs::exists(destination), "destination_exists", "Refusing to overwrite an existing file.");
    std::string nonce(16, '\0');
    sqlite3_randomness(static_cast<int>(nonce.size()), nonce.data());
    const auto temporary = ".kob-" + sha256_hex(nonce).substr(0, 32) + ".tmp";
#ifdef _WIN32
    const auto temp = directory / temporary;
    Handle file(CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    io(file.get() != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    const bool complete = WriteFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
        && written == bytes.size() && FlushFileBuffers(file.get());
    file.reset();
    if (!complete || !MoveFileExW(temp.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        io(false);
    }
#else
    Descriptor file(openat(anchor.fd, temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600));
    io(file.fd >= 0);
    std::size_t written = 0;
    while (written < bytes.size()) {
        const auto count = write(file.fd, bytes.data() + written, bytes.size() - written);
        if (count <= 0) break;
        written += static_cast<std::size_t>(count);
    }
    const bool complete = written == bytes.size() && fsync(file.fd) == 0 &&
        linkat(anchor.fd, temporary.c_str(), anchor.fd, filename.c_str(), 0) == 0;
    unlinkat(anchor.fd, temporary.c_str(), 0);
    io(complete);
    fsync(anchor.fd);
#endif
}

} // namespace kano::backlog_ops::artifact
