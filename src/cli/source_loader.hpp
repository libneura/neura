#pragma once

#include "c-import/c_import.hpp"
#include "neura-ir/ir.hpp"
#include "neura-ir/endpoints.hpp"
#include "parser/syntax.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace neura {

// An editor compilation reads open documents before disk, including new files.
// Scope is thread-local; ordinary CLI invocations retain strict disk behavior.
class SourceOverlayScope {
public:
    explicit SourceOverlayScope(const std::map<std::string, std::string, std::less<>>& sources,
                                bool allow_c_imports = false,
                                const std::set<std::string>* hidden_sources = nullptr);
    ~SourceOverlayScope();
    SourceOverlayScope(const SourceOverlayScope&) = delete;
    SourceOverlayScope& operator=(const SourceOverlayScope&) = delete;
private:
    const std::map<std::string, std::string, std::less<>>* previous_;
    bool previous_c_imports_;
    const std::set<std::string>* previous_hidden_;
};

// Lexes and parses `files` and the project modules they import. An import is
// searched for in the importing file's directory and then in each of `roots`.
// Std imports resolve only within the trusted standard library root.
std::vector<ParsedFile> read_sources(const std::vector<std::filesystem::path>& files,
                                     const std::vector<std::filesystem::path>& roots,
                                     const std::filesystem::path& library = {});

struct CImportOptions;

// Options for every later C import: include directories, definitions, and
// the libclang library.
void set_c_import_options(CImportOptions options);

// The module generated for the C header `header` (found as an import from
// the current directory would find it), for `neura c-bindings`.
std::string c_import_source(const std::filesystem::path& header, const std::vector<std::filesystem::path>& roots,
                            bool linked);

// Rebuilds the library files a .nir file names from `library` and links the file
// onto them, as importing it from source does, and throws a Diagnostic (E0706 or
// E0707) when the file's library identity is not what the installed library holds.
// `bytes` are the file's contents, the same bytes the caller builds from, so what
// is checked is what is built; `file` only names them. For a file before
// NeuraIR 1.21 that names a class type, the linked program, in which those
// types are read as optionals (legacy_optional.hpp), is returned to build
// in its place; otherwise nothing is.
std::optional<IrProgram> check_artifact_library(const std::filesystem::path& file,
                                                std::span<const std::uint8_t> bytes,
                                                const std::filesystem::path& library,
                                                std::size_t proof_fuel = default_proof_fuel);

IrProgram lower_sources(const std::vector<std::filesystem::path>& files,
                        const std::vector<std::filesystem::path>& roots,
                        const std::filesystem::path& library,
                        std::size_t proof_fuel = default_proof_fuel, BuildInputs build = {},
                        const ApplicationOptions& application = {});

} // namespace neura
