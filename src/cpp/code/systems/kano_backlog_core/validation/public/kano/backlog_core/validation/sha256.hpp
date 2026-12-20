#pragma once

#include <string>

namespace kano::backlog_core {

// Hash the exact bytes, including embedded NULs.
std::string sha256_hex(const std::string& value);

} // namespace kano::backlog_core
