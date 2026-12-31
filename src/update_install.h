#pragma once

#include <filesystem>
#include <string>

namespace relay_update {
// Run on the download worker. After preparation the ZIP belongs to the caller
// again. The resident helper still needs both commit and actual process exit.
std::string prepare_install(const std::filesystem::path& zip, const std::string& sha256, const std::string& version);
void commit_install();
void cancel_install();
std::string take_install_message();
}
