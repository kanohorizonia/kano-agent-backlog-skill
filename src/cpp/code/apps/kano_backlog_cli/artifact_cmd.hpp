#pragma once

#include <string>

namespace CLI { class App; }

namespace kano::backlog_cli {

CLI::App* register_artifact_commands(CLI::App& app, const std::string& path,
    const std::string& product, const std::string& sandbox, int& exit_code);
int artifact_usage_error();

} // namespace kano::backlog_cli
