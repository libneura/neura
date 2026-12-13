#include "commands.hpp"
#include "runner/module_archive.hpp"
#include "runner/module_bounds.hpp"

#include "decompiler/assembly.hpp"
#include "decompiler/decompile.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace neura::cli {

using neura::runner::read_file;
using neura::runner::write_file;

int disassemble(const Options& options) {
    write_text(options, neura::decompiler::disassemble(load_image(options.files.front())));
    return 0;
}

int decompile(const Options& options) {
    neura::decompiler::DecompileOptions decompile_options;
    decompile_options.provenance = options.provenance;
    const auto& path = options.files.front();
    std::string evidence;
    const auto image = [&] {
        if (path.extension() != ".nmod") return load_image(path);
        const auto archive = modules::decode(read_file(path));
        auto loaded = nvr::load(archive.image);
        modules::check_image(loaded, archive.capabilities);
        if (options.provenance) {
            evidence = "// Archive digest matches: an integrity check against damage, not authentication.\n"
                       "// Checked image structure and declared imports.\n"
                       "// Recorded " + std::to_string(archive.certified) +
                       (archive.certified == 1 ? " certificate and " : " certificates and ") +
                       std::to_string(archive.tested) + (archive.tested == 1 ? " tested law, " : " tested laws, ") +
                       "UNVERIFIED until neura prove checks them.\n";
            if (!archive.certificate.empty()) {
                evidence += "// Finite certificate present, UNVERIFIED. Use neura prove --verdict.\n";
                try {
                    evidence += "// Static step bound " + std::to_string(modules::static_bounds(loaded).maximum) + ".\n";
                } catch (const std::runtime_error&) {
                    evidence += "// No static step bound.\n";
                }
            }
        }
        return loaded;
    }();
    write_text(options, evidence + neura::decompiler::decompile(image, decompile_options).text);
    return 0;
}

int assemble(const Options& options) {
    const auto bytes = read_file(options.files.front());
    neura::nvr::Image image;
    try {
        image = neura::decompiler::assemble(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    } catch (const neura::decompiler::AssemblyError& error) {
        throw std::runtime_error(options.files.front().string() + ": " + error.what());
    }
    std::vector<std::uint8_t> encoded;
    try {
        encoded = neura::nvr::encode(image);
        // The assembled image passes the same validation as any other.
        neura::nvr::load(encoded);
    } catch (const std::invalid_argument& error) {
        throw std::runtime_error(options.files.front().string() + ": cannot encode the image: " + error.what());
    } catch (const neura::nvr::LoadError& error) {
        throw std::runtime_error(options.files.front().string() + ": the assembled image is " +
                                 std::string(neura::nvr::describe(error.kind)) + ": " + error.what());
    }
    write_file(*options.output, encoded);
    return 0;
}

} // namespace neura::cli
