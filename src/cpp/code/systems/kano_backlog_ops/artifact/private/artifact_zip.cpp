#include "artifact_store.hpp"

#include <zlib.h>
#include <cstdint>

namespace kano::backlog_ops::artifact {
namespace {

void valid(bool condition) {
    require(condition, "invalid_archive", "Expected one bounded, regular, named HTML entry in a valid ZIP.");
}

// Parse only the one-member ZIP32 profile. No filename from the archive is
// ever passed to the filesystem, even for a rejected archive.
struct Zip {
    std::string_view data;

    std::uint16_t u16(std::size_t at) const {
        valid(at + 2 <= data.size());
        return static_cast<unsigned char>(data[at]) |
               (static_cast<unsigned char>(data[at + 1]) << 8);
    }

    std::uint32_t u32(std::size_t at) const {
        return u16(at) | (static_cast<std::uint32_t>(u16(at + 2)) << 16);
    }

    void extra(std::size_t at, std::size_t size) const {
        const auto end = at + size;
        valid(end <= data.size());
        while (at < end) {
            valid(end - at >= 4);
            const auto tag = u16(at);
            // Timestamps and UID/GID metadata are inert. Reject alternate
            // paths, ZIP64, encryption and other extensions.
            valid(tag == 0x5455 || tag == 0x7875 || tag == 0x000a);
            at += 4u + u16(at + 2);
            valid(at <= end);
        }
    }
};

} // namespace

std::string extract_html(const std::string& bytes, const std::string& entry) {
    valid(safe_filename(entry) && entry.ends_with(".html") && bytes.size() >= 22);
    const Zip zip{bytes};
    const auto end = bytes.size() - 22;
    valid(zip.u32(end) == 0x06054b50 && zip.u16(end + 20) == 0 &&
          zip.u32(end + 4) == 0 && zip.u16(end + 8) == 1 && zip.u16(end + 10) == 1);
    const std::size_t cd = zip.u32(end + 16);
    valid(cd + 46 <= end && cd + zip.u32(end + 12) == end && zip.u32(cd) == 0x02014b50);
    const auto flags = zip.u16(cd + 8);
    const auto method = zip.u16(cd + 10);
    const auto crc = zip.u32(cd + 16);
    const std::size_t compressed = zip.u32(cd + 20);
    const std::size_t size = zip.u32(cd + 24);
    const auto attrs = zip.u32(cd + 38);
    const auto type = (attrs >> 16) & 0170000;
    valid((type == 0 || type == 0100000) && !(attrs & 0x410) &&
          !(flags & ~0x080e) && (method == 8 || (method == 0 && !(flags & 6))) &&
          size > 0 && size <= max_output && compressed > 0 && compressed <= max_payload);
    valid(zip.u16(cd + 34) == 0 && zip.u32(cd + 42) == 0 && zip.u16(cd + 32) == 0);
    const auto name_size = zip.u16(cd + 28);
    const auto extra_size = zip.u16(cd + 30);
    valid(cd + 46 + name_size + extra_size == end && name_size == entry.size() &&
          zip.data.substr(cd + 46, name_size) == entry);
    zip.extra(cd + 46 + name_size, extra_size);

    valid(zip.u32(0) == 0x04034b50 && zip.u16(4) == zip.u16(cd + 6) &&
          zip.u16(6) == flags && zip.u16(8) == method &&
          zip.u16(26) == name_size && zip.data.substr(30, name_size) == entry);
    const std::size_t start = 30u + name_size + zip.u16(28);
    valid(start + compressed <= cd);
    zip.extra(30u + name_size, zip.u16(28));
    const auto sizes_match = [&](std::size_t offset) {
        return zip.u32(offset) == crc && zip.u32(offset + 4) == compressed && zip.u32(offset + 8) == size;
    };
    if (flags & 8) {
        valid((zip.u32(14) == 0 && zip.u32(18) == 0 && zip.u32(22) == 0) || sizes_match(14));
        auto descriptor = start + compressed;
        if (descriptor + 16 == cd && zip.u32(descriptor) == 0x08074b50) descriptor += 4;
        valid(descriptor + 12 == cd && sizes_match(descriptor));
    } else {
        valid(start + compressed == cd && sizes_match(14));
    }

    std::string output;
    if (method == 0) {
        valid(size == compressed);
        output.assign(bytes, start, size);
    } else {
        output.resize(size + 1);
        z_stream stream{};
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data() + start));
        stream.avail_in = static_cast<uInt>(compressed);
        stream.next_out = reinterpret_cast<Bytef*>(output.data());
        stream.avail_out = static_cast<uInt>(output.size());
        valid(inflateInit2(&stream, -MAX_WBITS) == Z_OK);
        const auto result = inflate(&stream, Z_FINISH);
        inflateEnd(&stream);
        valid(result == Z_STREAM_END && stream.total_in == compressed && stream.total_out == size);
        output.resize(size);
    }
    valid(crc32(0, reinterpret_cast<const Bytef*>(output.data()), static_cast<uInt>(size)) == crc);
    return output;
}

} // namespace kano::backlog_ops::artifact
