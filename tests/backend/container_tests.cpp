// The native executable's policy (src/launcher/container.cpp): version 5
// adds the ebpf capability bit and is written only when ebpf is granted, so
// executables without it keep versions 3 and 4 and their bytes; a version 4
// file with the bit is refused, as is a version newer than this reader's.

#include "fixtures.hpp"
#include "launcher/container.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace neura::testing {
namespace {

namespace fs = std::filesystem;
using launcher::Policy;

struct Written {
    fs::path path;
    std::vector<std::uint8_t> bytes;
};

Written write(const Policy& policy, const std::string& name) {
    const auto path = fs::temp_directory_path() / ("neura-container-" + name + ".bin");
    const std::vector<std::uint8_t> fake_launcher{'L', 'A', 'U', 'N', 'C', 'H'};
    const std::vector<std::uint8_t> image{'I', 'M', 'G'};
    launcher::write_executable(path, fake_launcher, image, policy);
    Written written{path, {}};
    {
        // Closed before the remove: Windows refuses to delete a file that is open.
        std::ifstream input(path, std::ios::binary);
        written.bytes.assign(std::istreambuf_iterator<char>(input), {});
    }
    fs::remove(path);
    return written;
}

// The footer's version field: 12 bytes before the 8-byte magic at the end.
std::uint32_t version_of(const std::vector<std::uint8_t>& bytes) {
    const auto at = bytes.size() - 12;
    return bytes[at] | (bytes[at + 1] << 8) | (bytes[at + 2] << 16) | (static_cast<std::uint32_t>(bytes[at + 3]) << 24);
}

std::vector<std::uint8_t> with_version(std::vector<std::uint8_t> bytes, std::uint32_t version) {
    const auto at = bytes.size() - 12;
    for (int k = 0; k < 4; ++k) bytes[at + k] = static_cast<std::uint8_t>(version >> (8 * k));
    return bytes;
}

std::string refusal(const std::vector<std::uint8_t>& bytes) {
    try {
        launcher::read_container(bytes);
    } catch (const std::runtime_error& error) {
        return error.what();
    }
    return {};
}

Policy granting(bool ebpf, bool scoped) {
    Policy policy;
    policy.capabilities.net = true;
    policy.capabilities.ebpf = ebpf;
    if (scoped) {
        policy.capabilities.http_client = true;
        policy.capabilities.http_client_origins = std::vector<std::string>{"https://example.com"};
    }
    return policy;
}

NEURA_TEST(format, container_version_follows_the_policy) {
    const auto plain = write(granting(false, false), "plain");
    check_equal(version_of(plain.bytes), std::uint32_t{3}, "no origins and no ebpf: version 3");
    const auto scoped = write(granting(false, true), "scoped");
    check_equal(version_of(scoped.bytes), std::uint32_t{4}, "an origin list without ebpf: version 4");
    const auto ebpf = write(granting(true, false), "ebpf");
    check_equal(version_of(ebpf.bytes), std::uint32_t{5}, "ebpf: version 5");
    const auto both = write(granting(true, true), "both");
    check_equal(version_of(both.bytes), std::uint32_t{5}, "ebpf and an origin list: version 5");
}

NEURA_TEST(format, container_policies_round_trip) {
    const auto scoped = launcher::read_container(write(granting(false, true), "scoped").bytes);
    check_equal(scoped.version, std::uint32_t{4}, "version 4 reads");
    check(!scoped.policy.capabilities.ebpf, "version 4 has no ebpf");
    check(scoped.policy.capabilities.http_client_origins &&
              scoped.policy.capabilities.http_client_origins->size() == 1,
          "version 4 keeps its origin list");
    const auto ebpf = launcher::read_container(write(granting(true, false), "ebpf").bytes);
    check(ebpf.policy.capabilities.ebpf && ebpf.policy.capabilities.net, "version 5 grants ebpf");
    check(!ebpf.policy.capabilities.http_client_origins, "version 5 without the flag has no origin list");
    const auto both = launcher::read_container(write(granting(true, true), "both").bytes);
    check(both.policy.capabilities.ebpf, "version 5 with origins grants ebpf");
    check(both.policy.capabilities.http_client_origins &&
              both.policy.capabilities.http_client_origins->front() == "https://example.com",
          "version 5 keeps its origin list");
    check_equal(launcher::read_container(write(granting(false, false), "plain").bytes).version, std::uint32_t{3},
                "version 3 reads");
}

NEURA_TEST(format, container_refuses_the_ebpf_bit_before_version_5) {
    // The checksum covers the policy and the image, not the footer's version, so relabelling a version 5 file
    // shows what an older layout makes of the bit.
    const auto ebpf = write(granting(true, false), "relabel").bytes;
    const auto as_v4 = refusal(with_version(ebpf, 4));
    check(!as_v4.empty(), "a version 4 file with the ebpf bit is refused");
    const auto as_v3 = refusal(with_version(ebpf, 3));
    check(as_v3.find("reserved capability bits") != std::string::npos, "version 3 refuses the bit: " + as_v3);
    // A reader refuses a version newer than its own with this message: a version 4 reader meets version 5 so.
    const auto newer = refusal(with_version(ebpf, launcher::container_version + 1));
    check(newer.find("unsupported container version 6") != std::string::npos, "a newer version: " + newer);
}

} // namespace
} // namespace neura::testing
