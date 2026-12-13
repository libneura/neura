#pragma once
#include <filesystem>
#include <string>
#include <vector>
namespace neura::tooling {
// `library` is the standard library beside the executable, which the server
// uses when the client names none and none is found in the workspace.
int run_lsp(const std::vector<std::string> &arguments, const std::filesystem::path &library = {});
// `neura rename [-I <dir>]... <file.nra> <line>:<column> <new-name>`.
int run_rename(const std::vector<std::string> &arguments, const std::filesystem::path &library);
}
