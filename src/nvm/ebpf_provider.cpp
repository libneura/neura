// The eBPF provider: neura.net.ebpf.* over bpf(2) on Linux (B5-DESIGN.md,
// RULINGS-24). Every call needs the ebpf and net groups. Programs and maps
// are IDs of their own table, never descriptors; a program remembers its
// attachments, and neura.net.ebpf.close detaches them before closing it. A
// map closes through neura.net.ebpf.map_close, and not while a program is
// attached to it.
// Elsewhere each service answers Unsupported after the capability check.

#include "provider_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>

#ifdef __linux__
#include <fcntl.h>
#include <linux/bpf.h>
#include <netinet/in.h>
#include <linux/magic.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace neura::nvm::provider {

namespace {

HostSignature ebpf_signature(std::string name, std::vector<HostType> parameters, HostType success) {
    return signature("neura.net.ebpf." + std::move(name), std::move(parameters), std::move(success));
}

#ifdef __linux__

// The longest verifier log a rejection carries, with its truncation note.
constexpr std::size_t max_log_bytes = 64U << 10;
constexpr std::string_view truncated_note = "\n(verifier log truncated at 64 KiB)";

using Object = StandardServices::Tables::EbpfObject;

long bpf(int command, bpf_attr& attr) {
    long result;
    do {
        result = ::syscall(__NR_bpf, command, &attr, sizeof attr);
    } while (result < 0 && errno == EINTR);
    return result;
}

HostCompletion errno_failure() { return fail(host_error::from_errno(errno)); }

#ifndef IPPROTO_MPTCP
#define IPPROTO_MPTCP 262
#endif

int socket_option(int descriptor, int name) {
    int value = -1;
    socklen_t size = sizeof value;
    return ::getsockopt(descriptor, SOL_SOCKET, name, &value, &size) == 0 ? value : -1;
}

// What Std.Net.Mesh.Ebpf.map_update_socket passes: a TcpSocket's ID, which
// names a TCP or MPTCP stream over IPv4 or IPv6 that TcpSocket.connect or
// TcpServer.accept opened and its task holds (never one a listener handed
// off and no task has adopted yet).
bool tcp_socket_value(const StandardServices::Tables& tables, std::int64_t id) {
    const auto socket = tables.sockets.find(id);
    if (socket == tables.sockets.end() || socket->second.raw || socket->second.listener ||
        socket->second.datagram || socket->second.pipe || tables.unadopted.contains({0, id})) {
        return false;
    }
    const int descriptor = static_cast<int>(socket->second.descriptor);
    const int domain = socket_option(descriptor, SO_DOMAIN);
    const int protocol = socket_option(descriptor, SO_PROTOCOL);
    return (domain == AF_INET || domain == AF_INET6) && socket_option(descriptor, SO_TYPE) == SOCK_STREAM &&
           (protocol == IPPROTO_TCP || protocol == IPPROTO_MPTCP);
}

// The program type and expected attach type of attach point 0 SockOps, 1
// SkMsg, 2 SkLookup.
struct ProgramKind {
    bpf_prog_type type;
    bpf_attach_type attach;
};
constexpr ProgramKind program_kinds[] = {
    {BPF_PROG_TYPE_SOCK_OPS, BPF_CGROUP_SOCK_OPS},
    {BPF_PROG_TYPE_SK_MSG, BPF_SK_MSG_VERDICT},
    {BPF_PROG_TYPE_SK_LOOKUP, BPF_SK_LOOKUP},
};

void copy_name(char (&field)[BPF_OBJ_NAME_LEN], const std::string& name) {
    std::memset(field, 0, sizeof field);
    std::memcpy(field, name.data(), std::min(name.size(), sizeof field - 1));
}

bool valid_name(const std::string& name) {
    return !name.empty() && name.size() < BPF_OBJ_NAME_LEN && name.find('\0') == std::string::npos;
}

// Detaches what a program attached, ignoring failures: the target may already
// be gone.
void release(Object& object) {
    for (const auto& attachment : object.attachments) {
        if (attachment.link) {
            ::close(attachment.descriptor);
            continue;
        }
        bpf_attr attr{};
        attr.target_fd = static_cast<std::uint32_t>(attachment.descriptor);
        attr.attach_bpf_fd = static_cast<std::uint32_t>(object.descriptor);
        attr.attach_type = static_cast<std::uint32_t>(attachment.attach_type);
        bpf(BPF_PROG_DETACH, attr);
        if (attachment.owned) ::close(attachment.descriptor);
    }
    object.attachments.clear();
    ::close(object.descriptor);
}

#endif

} // namespace

std::optional<std::uint32_t> ebpf_attachment_refusal(const StandardServices::Tables::EbpfObject& program,
                                                     const StandardServices::Tables::EbpfObject::Attachment& candidate) {
    if (program.attachments.size() >= max_ebpf_attachments) return host_error::other;
    for (const auto& held : program.attachments) {
        const bool same = candidate.map != 0 ? held.map == candidate.map
                                             : held.map == 0 && held.device == candidate.device &&
                                                   held.inode == candidate.inode;
        if (same) return host_error::already_exists;
    }
    return std::nullopt;
}

EbpfTarget open_ebpf_target(const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes,
                            const std::string& path, std::int32_t target) {
    EbpfTarget opened;
#ifndef __linux__
    (void)capabilities, (void)prefixes, (void)path, (void)target;
    opened.error = host_error::unsupported;
#else
    if (path.empty() || path.find('\0') != std::string::npos || (target != 0 && target != 2)) {
        opened.error = host_error::invalid_input;
        return opened;
    }
    // The one check of the path, before any system call uses it. A namespace
    // file under /proc/<pid>/ns is a link whose text (net:[inode]) names no
    // path and which only the kernel follows: there the link's own place is
    // checked, and only in procfs, where a program cannot make or replace a
    // link. Any other path is checked after following its final link. Under
    // prefixes the path is resolved once and walked from the directory above
    // the prefix without following a link (check_path_at), and the target is
    // opened from the checked directory: without following a link, or, for
    // the namespace link in procfs, following only that link.
    const int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY | (target == 0 ? O_DIRECTORY : 0);
    int descriptor = -1;
    if (prefixes.empty()) {
        const auto granted = granted_path(capabilities, prefixes, path, true);
        if (granted.error != 0) {
            opened.error = granted.error;
            return opened;
        }
        descriptor = ::open(granted.path.c_str(), flags);
        if (descriptor < 0) {
            opened.error = host_error::from_errno(errno);
            return opened;
        }
    } else {
        CheckedPath checked;
        bool in_procfs = false;
        if (target == 2) {
            checked = check_path_at(capabilities, prefixes, path, false);
            struct statfs parent {};
            in_procfs = checked.error == 0 && checked.directory >= 0 && ::fstatfs(checked.directory, &parent) == 0 &&
                        parent.f_type == PROC_SUPER_MAGIC;
        }
        if (!in_procfs) checked = check_path_at(capabilities, prefixes, path, true);
        if (checked.error != 0) {
            opened.error = checked.error;
            return opened;
        }
        descriptor = retry_openat(checked.directory, checked.name.c_str(), flags | (in_procfs ? 0 : O_NOFOLLOW));
        if (descriptor < 0) {
            opened.error = in_procfs ? host_error::from_errno(errno)
                                     : nofollow_failure(checked.directory, checked.name.c_str(), errno);
            return opened;
        }
    }
    struct stat status {};
    struct statfs system {};
    const bool read = ::fstat(descriptor, &status) == 0 && ::fstatfs(descriptor, &system) == 0;
    const bool suits = read && (target == 0 ? S_ISDIR(status.st_mode) && system.f_type == CGROUP2_SUPER_MAGIC
                                            : system.f_type == NSFS_MAGIC);
    if (!suits) {
        ::close(descriptor);
        opened.error = host_error::invalid_input;
        return opened;
    }
    opened.descriptor = descriptor;
    opened.device = static_cast<std::uint64_t>(status.st_dev);
    opened.inode = static_cast<std::uint64_t>(status.st_ino);
#endif
    return opened;
}

void add_ebpf_services(const Adder& add, StandardServices::Tables& tables, const Capabilities& capabilities,
                       const std::vector<ResolvedPath>& prefixes_in) {
    auto* table = &tables;
    const auto* granted = &capabilities;
    const auto* prefixes = &prefixes_in;
    // The group also needs the network group, as raw sockets do.
    const auto allowed = [granted] { return granted->ebpf && granted->net; };

    const auto load_signature = ebpf_signature("prog_load", {int32(), text(), text(), byte_list()},
                                               tuple({int32(), int64(), text()}));
    const auto map_signature = ebpf_signature("map_create", {int32(), text(), int32(), int32()}, int64());
    const auto attach_signature = ebpf_signature("prog_attach", {int64(), int32(), text(), int64()}, void_type());
    const auto update_signature = ebpf_signature("map_update", {int64(), byte_list(), int64()}, void_type());
    const auto close_signature = ebpf_signature("close", {int64()}, void_type());
    const auto map_close_signature = ebpf_signature("map_close", {int64()}, void_type());

#ifndef __linux__
    (void)table, (void)prefixes;
    const FunctionService::Handler unsupported = [=](const HostRequest&) {
        return allowed() ? fail(host_error::unsupported) : denied();
    };
    for (const auto* signature : {&load_signature, &map_signature, &attach_signature, &update_signature,
                                  &close_signature, &map_close_signature}) {
        add(*signature, unsupported);
    }
#else
    const auto remember = [table](Object object) {
        const auto id = table->next_ebpf++;
        table->ebpf.emplace(id, std::move(object));
        return id;
    };
    const auto find = [table](const HostValue& id, bool program) -> Object* {
        const auto found = table->ebpf.find(as_int64(id));
        return found == table->ebpf.end() || found->second.program != program ? nullptr : &found->second;
    };

    // [0, ID, ""] for a loaded program; [1, 0, log] for one the verifier
    // rejected, with the log capped at 64 KiB. Errors: 2 without CAP_BPF, 4
    // for other refusals.
    add(load_signature, [=](const HostRequest& request) {
        if (!allowed()) return denied();
        const auto point = as_int32(request.arguments.at(0));
        const auto& name = request.arguments.at(1).bytes;
        const auto& license = request.arguments.at(2).bytes;
        const auto& code = request.arguments.at(3).bytes;
        if (point < 0 || point > 2 || !valid_name(name) || license.empty() ||
            license.find('\0') != std::string::npos || code.empty() || code.size() % sizeof(bpf_insn) != 0 ||
            code.size() / sizeof(bpf_insn) > 1'000'000) {
            return fail(host_error::invalid_input);
        }
        if (table->ebpf.size() >= max_open_ids) return fail(host_error::other);
        std::string log(max_log_bytes, '\0');
        bpf_attr attr{};
        attr.prog_type = program_kinds[point].type;
        attr.expected_attach_type = program_kinds[point].attach;
        attr.insn_cnt = static_cast<std::uint32_t>(code.size() / sizeof(bpf_insn));
        attr.insns = reinterpret_cast<std::uint64_t>(code.data());
        attr.license = reinterpret_cast<std::uint64_t>(license.c_str());
        attr.log_level = 1;
        attr.log_size = static_cast<std::uint32_t>(log.size());
        attr.log_buf = reinterpret_cast<std::uint64_t>(log.data());
        copy_name(attr.prog_name, name);
        const auto descriptor = bpf(BPF_PROG_LOAD, attr);
        const int error = errno;
        if (descriptor >= 0) {
            ::fcntl(static_cast<int>(descriptor), F_SETFD, FD_CLOEXEC);
            const auto id = remember({static_cast<int>(descriptor), true, point, 0, {}});
            return HostCompletion::ok(tuple_value({int32_value(0), int64_value(id), bytes_value({})}));
        }
        log.resize(::strnlen(log.data(), log.size()));
        if (error == EPERM) return fail(host_error::permission_denied);
        if ((error == EACCES || error == EINVAL || error == ENOSPC) && !log.empty()) {
            if (error == ENOSPC || log.size() + 1 >= max_log_bytes) {
                log.resize(max_log_bytes - truncated_note.size());
                log += truncated_note;
            }
            return HostCompletion::ok(tuple_value({int32_value(1), int64_value(0), bytes_value(std::move(log))}));
        }
        return fail(error == EACCES ? host_error::invalid_input : host_error::from_errno(error));
    });

    // Kind 0 sockmap, 1 sockhash; the value is a socket descriptor (4 bytes).
    add(map_signature, [=](const HostRequest& request) {
        if (!allowed()) return denied();
        const auto kind = as_int32(request.arguments.at(0));
        const auto& name = request.arguments.at(1).bytes;
        const auto key_size = as_int32(request.arguments.at(2));
        const auto entries = as_int32(request.arguments.at(3));
        if (kind < 0 || kind > 1 || !valid_name(name) || entries < 1 || (kind == 0 && key_size != 4) ||
            key_size < 1 || key_size > 512) {
            return fail(host_error::invalid_input);
        }
        if (table->ebpf.size() >= max_open_ids) return fail(host_error::other);
        bpf_attr attr{};
        attr.map_type = kind == 0 ? BPF_MAP_TYPE_SOCKMAP : BPF_MAP_TYPE_SOCKHASH;
        attr.key_size = static_cast<std::uint32_t>(key_size);
        attr.value_size = 4;
        attr.max_entries = static_cast<std::uint32_t>(entries);
        copy_name(attr.map_name, name);
        const auto descriptor = bpf(BPF_MAP_CREATE, attr);
        if (descriptor < 0) return errno_failure();
        ::fcntl(static_cast<int>(descriptor), F_SETFD, FD_CLOEXEC);
        return HostCompletion::ok(int64_value(remember({static_cast<int>(descriptor), false, kind, key_size, {}})));
    });

    // Target 0 a cgroup v2 directory (SockOps), 1 a map (SkMsg), 2 a network
    // namespace file (SkLookup, through a link).
    add(attach_signature, [=](const HostRequest& request) {
        if (!allowed()) return denied();
        auto* program = find(request.arguments.at(0), true);
        const auto target = as_int32(request.arguments.at(1));
        const auto& path = request.arguments.at(2).bytes;
        if (program == nullptr || target != program->kind) return fail(host_error::invalid_input);
        Object::Attachment attachment;
        attachment.attach_type = program_kinds[target].attach;
        if (target == 1) {
            const auto* map = find(request.arguments.at(3), false);
            if (map == nullptr) return fail(host_error::invalid_input);
            attachment.descriptor = map->descriptor;
            attachment.owned = false;
            attachment.map = as_int64(request.arguments.at(3));
            if (const auto refusal = ebpf_attachment_refusal(*program, attachment)) return fail(*refusal);
        } else {
            const auto opened = open_ebpf_target(*granted, *prefixes, path, target);
            if (opened.error != 0) return fail(opened.error);
            attachment.descriptor = opened.descriptor;
            attachment.device = opened.device;
            attachment.inode = opened.inode;
            if (const auto refusal = ebpf_attachment_refusal(*program, attachment)) {
                ::close(opened.descriptor);
                return fail(*refusal);
            }
        }
        bpf_attr attr{};
        long result;
        if (target == 2) {
            attr.link_create.prog_fd = static_cast<std::uint32_t>(program->descriptor);
            attr.link_create.target_fd = static_cast<std::uint32_t>(attachment.descriptor);
            attr.link_create.attach_type = BPF_SK_LOOKUP;
            result = bpf(BPF_LINK_CREATE, attr);
            const int error = errno;
            ::close(attachment.descriptor);
            if (result < 0) return fail(host_error::from_errno(error));
            attachment.descriptor = static_cast<int>(result);
            attachment.link = true;
        } else {
            attr.target_fd = static_cast<std::uint32_t>(attachment.descriptor);
            attr.attach_bpf_fd = static_cast<std::uint32_t>(program->descriptor);
            attr.attach_type = static_cast<std::uint32_t>(attachment.attach_type);
            result = bpf(BPF_PROG_ATTACH, attr);
            if (result < 0) {
                const int error = errno;
                if (attachment.owned) ::close(attachment.descriptor);
                return fail(host_error::from_errno(error));
            }
        }
        program->attachments.push_back(attachment);
        return HostCompletion::ok();
    });

    // The socket ID names a TcpSocket's stream (tcp_socket_value).
    add(update_signature, [=](const HostRequest& request) {
        if (!allowed()) return denied();
        const auto* map = find(request.arguments.at(0), false);
        const auto& key = request.arguments.at(1).bytes;
        const auto socket_id = as_int64(request.arguments.at(2));
        if (map == nullptr || key.size() != static_cast<std::size_t>(map->key_size) ||
            !tcp_socket_value(*table, socket_id)) {
            return fail(host_error::invalid_input);
        }
        const auto value = static_cast<std::uint32_t>(table->sockets.at(socket_id).descriptor);
        bpf_attr attr{};
        attr.map_fd = static_cast<std::uint32_t>(map->descriptor);
        attr.key = reinterpret_cast<std::uint64_t>(key.data());
        attr.value = reinterpret_cast<std::uint64_t>(&value);
        attr.flags = BPF_ANY;
        if (bpf(BPF_MAP_UPDATE_ELEM, attr) < 0) return errno_failure();
        return HostCompletion::ok();
    });

    // A program: detaches it, then closes it.
    add(close_signature, [=](const HostRequest& request) {
        if (!allowed()) return denied();
        const auto found = table->ebpf.find(as_int64(request.arguments.at(0)));
        if (found == table->ebpf.end() || !found->second.program) return fail(host_error::invalid_input);
        release(found->second);
        table->ebpf.erase(found);
        return HostCompletion::ok();
    });

    // A map that no program is attached to: Busy while one is, since the
    // program's detach names the map's descriptor.
    add(map_close_signature, [=](const HostRequest& request) {
        if (!allowed()) return denied();
        const auto id = as_int64(request.arguments.at(0));
        const auto found = table->ebpf.find(id);
        if (found == table->ebpf.end() || found->second.program) return fail(host_error::invalid_input);
        for (const auto& entry : table->ebpf) {
            if (std::ranges::any_of(entry.second.attachments, [id](const Object::Attachment& a) { return a.map == id; }))
                return fail(host_error::busy);
        }
        ::close(found->second.descriptor);
        table->ebpf.erase(found);
        return HostCompletion::ok();
    });
#endif
}

void close_ebpf(StandardServices::Tables& tables) {
#ifdef __linux__
    // Programs first, so a detach still finds the map it was attached to.
    for (auto& [id, object] : tables.ebpf) {
        if (object.program) release(object);
    }
    for (auto& [id, object] : tables.ebpf) {
        if (!object.program) ::close(object.descriptor);
    }
#endif
    tables.ebpf.clear();
    tables.next_ebpf = 1;
}

} // namespace neura::nvm::provider
