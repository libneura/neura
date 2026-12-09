#pragma once

// Authorize explicit TLS paths before opening them for reading, then validate
// the opened file and give OpenSSL bytes from that same handle.
#include "provider_internal.hpp"
#include "platform/file.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <ctime>
#include <iterator>
#ifdef _WIN32
#include "platform/text.hpp"
#include "platform/windows.hpp"
#include <cstring>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(F_GETPATH) || (defined(__FreeBSD__) && defined(F_KINFO))
#include <sys/param.h>
#endif
#if defined(__FreeBSD__) && defined(F_KINFO)
#include <sys/user.h>
#endif
#if defined(__linux__)
#include <string>
#include <sys/syscall.h>
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#endif
#endif
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

namespace neura::nvm::provider::tls_material {

inline bool path_permitted(const ResolvedPath& path, const std::vector<ResolvedPath>& prefixes) {
    return std::any_of(prefixes.begin(), prefixes.end(), [&](const auto& prefix) { return path.within(prefix); });
}

// Split an already resolved absolute pathname without doing another lookup.
inline ResolvedPath resolved_name(std::string_view name) {
    ResolvedPath path;
    while (!name.empty()) {
        const auto end = name.find('/');
        if (end != 0) path.components.emplace_back(name.substr(0, end));
        if (end == std::string_view::npos) break;
        name.remove_prefix(end + 1);
    }
    return path;
}

#ifdef _WIN32

inline bool drive_path(std::wstring_view path) {
    if (path.size() < 3 || path[1] != L':' || path[2] != L'\\') return false;
    const auto drive = path[0];
    return (drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z');
}

inline std::uint32_t qualify_local_path(std::wstring& path) {
    std::wstring full(MAX_PATH, L'\0');
    for (;;) {
        const DWORD size = ::GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
        if (!size) return host_error::from_win32(::GetLastError());
        if (size < full.size()) { full.resize(size); break; }
        full.resize(size);
    }
    if (!drive_path(full) || ::GetDriveTypeW(full.substr(0, 3).c_str()) == DRIVE_REMOTE)
        return host_error::invalid_input;
    path = std::move(full);
    return 0;
}

inline constexpr DWORD share_all = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// Read the substitute name, which the filesystem actually follows. The
// optional print name can differ. The fixed layouts are defined by
// REPARSE_DATA_BUFFER for symbolic links and mount points.
inline std::uint32_t link_target(const std::wstring& path, std::wstring& target, bool& relative) {
    const platform::UniqueFile link(::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, share_all, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!link) return host_error::from_win32(::GetLastError());
    std::array<unsigned char, MAXIMUM_REPARSE_DATA_BUFFER_SIZE> data;
    DWORD size = 0;
    if (!::DeviceIoControl(link.get(), FSCTL_GET_REPARSE_POINT, nullptr, 0, data.data(),
                           static_cast<DWORD>(data.size()), &size, nullptr))
        return host_error::from_win32(::GetLastError());
    if (size < 8) return host_error::invalid_input;

    DWORD tag;
    std::memcpy(&tag, data.data(), sizeof tag);
    if (tag != IO_REPARSE_TAG_SYMLINK && tag != IO_REPARSE_TAG_MOUNT_POINT) return host_error::unsupported;
    const bool symbolic = tag == IO_REPARSE_TAG_SYMLINK;
    const std::size_t path_offset = symbolic ? 20 : 16;
    if (size < path_offset) return host_error::invalid_input;
    WORD offset, length;
    std::memcpy(&offset, data.data() + 8, sizeof offset);
    std::memcpy(&length, data.data() + 10, sizeof length);
    if (!length || length % sizeof(wchar_t) || offset % sizeof(wchar_t) ||
        path_offset + offset + length > size)
        return host_error::invalid_input;
    target.resize(length / sizeof(wchar_t));
    std::memcpy(target.data(), data.data() + path_offset + offset, length);
    DWORD flags = 0;
    if (symbolic) std::memcpy(&flags, data.data() + 16, sizeof flags);
    if (flags > 1) return host_error::invalid_input;
    relative = flags == 1;
    if (!relative) {
        if (target.starts_with(L"\\??\\") || target.starts_with(L"\\\\?\\")) target.erase(0, 4);
        if (!drive_path(target)) return host_error::invalid_input;
    } else if (target.front() == L'\\' || target.front() == L'/' || target.find(L':') != std::wstring::npos) {
        return host_error::invalid_input;
    }
    const auto text = platform::try_to_utf8(target);
    return text ? windows_path_error(*text) : host_error::invalid_input;
}

// Inspect path components before traversing a reparse point. This rejects
// UNC and device targets before reading attributes or bytes from them.
inline std::uint32_t resolve_local_path(std::wstring& path) {
    for (int links = 0; links <= 40; ++links) {
        if (const auto error = qualify_local_path(path)) return error;
        bool follow = false;
        for (std::size_t start = 3; start < path.size();) {
            const auto end = std::min(path.find(L'\\', start), path.size());
            const auto component = L"\\\\?\\" + path.substr(0, end);
            const auto attributes = ::GetFileAttributesW(component.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) return host_error::from_win32(::GetLastError());
            if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                std::wstring target;
                bool relative = false;
                if (const auto error = link_target(component, target, relative)) return error;
                if (relative) target.insert(0, path.substr(0, start));
                path = target + path.substr(end);
                follow = true;
                break;
            }
            start = end + 1;
        }
        if (!follow) return 0;
    }
    return host_error::other;
}

inline std::uint32_t windows_name_error(std::wstring name, const std::vector<ResolvedPath>& prefixes) {
    if (name.starts_with(L"\\\\?\\")) name.erase(0, 4);
    if (!drive_path(name)) return host_error::invalid_input;
    std::replace(name.begin(), name.end(), L'\\', L'/');
    const auto utf8 = platform::try_to_utf8(name);
    if (!utf8) return host_error::unsupported;
    return prefixes.empty() || path_permitted(resolved_name(*utf8), prefixes) ? 0 : host_error::capability_denied;
}

#endif

inline std::uint32_t opened_path_error(platform::native_file file, const std::vector<ResolvedPath>& prefixes) {
#ifdef _WIN32
    std::wstring name(512, L'\0');
    for (;;) {
        const auto size = ::GetFinalPathNameByHandleW(file, name.data(), static_cast<DWORD>(name.size()),
                                                     FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (!size) return host_error::from_win32(::GetLastError());
        if (size < name.size()) { name.resize(size); break; }
        name.resize(size);
    }
    return windows_name_error(std::move(name), prefixes);
#else
    std::string name;
#if defined(__linux__)
    name.resize(512);
    const auto link = "/proc/self/fd/" + std::to_string(file);
    for (;;) {
        const auto size = ::readlink(link.c_str(), name.data(), name.size());
        // Without procfs the opened object cannot be checked against the prefixes.
        if (size < 0) return errno == ENOENT || errno == ENOTDIR || errno == EACCES || errno == EPERM
            ? host_error::unsupported : host_error::from_errno(errno);
        if (static_cast<std::size_t>(size) < name.size()) { name.resize(static_cast<std::size_t>(size)); break; }
        if (name.size() >= 1024 * 1024) return host_error::invalid_input;
        name.resize(name.size() * 2);
    }
    // An unlinked object has no authorizable pathname.
    if (name.ends_with(" (deleted)")) return host_error::capability_denied;
#elif defined(F_GETPATH)
    char buffer[MAXPATHLEN]{};
    if (::fcntl(file, F_GETPATH, buffer) != 0) return host_error::from_errno(errno);
    name.assign(buffer, std::find(std::begin(buffer), std::end(buffer), '\0'));
#elif defined(__FreeBSD__) && defined(F_KINFO)
    struct kinfo_file info{};
    info.kf_structsize = sizeof(info);
    if (::fcntl(file, F_KINFO, &info) != 0) return host_error::from_errno(errno);
    name.assign(info.kf_path, std::find(std::begin(info.kf_path), std::end(info.kf_path), '\0'));
#else
    (void)file;
    return host_error::unsupported;
#endif
    return name.starts_with('/') && path_permitted(resolved_name(name), prefixes) ?
        0 : host_error::capability_denied;
#endif
}

#if defined(__linux__)
// Opens `candidate`, a name resolve_path gave, as an O_PATH handle. The
// handle names the object without opening it, so a FIFO or device is not
// opened. The name has no symbolic link once resolved, and openat2 with
// RESOLVE_NO_SYMLINKS refuses one in any component (ELOOP): a directory
// swapped for a link after the check cannot redirect the open. Without
// openat2 (ENOSYS before Linux 5.6, or EPERM from a seccomp filter) the
// O_PATH open follows such a link in a directory component, and the
// descriptor-to-path check of the handle rejects where it leads before
// anything is opened for reading.
inline platform::native_file open_name(const std::string& candidate) {
#if defined(SYS_openat2) && defined(RESOLVE_NO_SYMLINKS)
    open_how how{};
    how.flags = O_PATH | O_CLOEXEC;
    how.resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    const auto opened = ::syscall(SYS_openat2, AT_FDCWD, candidate.c_str(), &how, sizeof how);
    if (opened >= 0 || (errno != ENOSYS && errno != EPERM)) return static_cast<platform::native_file>(opened);
#endif
    return ::open(candidate.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW);
}
#endif

#ifndef _WIN32
// Opens a resolved credential name for reading without blocking. Under path
// prefixes the open refuses a symbolic link (ELOOP): with O_NOFOLLOW_ANY
// (macOS 11 and later) in every component, so a directory swapped for a link
// after the checks makes the open fail instead of following it; elsewhere,
// with O_NOFOLLOW, only in the final component. macOS 26 rejects the two
// flags together with EINVAL, so exactly one of them is passed.
inline platform::native_file open_for_reading(const std::string& candidate, bool restricted) {
    auto flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
    if (restricted) {
#ifdef O_NOFOLLOW_ANY
        flags |= O_NOFOLLOW_ANY;
#else
        flags |= O_NOFOLLOW;
#endif
    }
    return ::open(candidate.c_str(), flags);
}
#endif

// Overwrites `size` bytes that may have held private-key material (OPENSSL_cleanse, which the compiler does not
// remove).
inline void cleanse(void* data, std::size_t size) {
    if (data && size > 0) OPENSSL_cleanse(data, size);
}

// Overwrites a string that may hold private-key material and leaves it empty.
inline void cleanse(std::string& text) {
    cleanse(text.data(), text.size());
    text.clear();
}

// Overwrites a buffer when the scope that holds it ends, however it ends: the read buffer, the bytes read and
// every copy of a key file's contents that the providers keep while they load it.
class Cleansed {
public:
    explicit Cleansed(std::string& text) : text_(&text) {}
    Cleansed(void* data, std::size_t size) : data_(data), size_(size) {}
    Cleansed(const Cleansed&) = delete;
    Cleansed& operator=(const Cleansed&) = delete;
    ~Cleansed() {
        if (text_) cleanse(*text_);
        cleanse(data_, size_);
    }

private:
    std::string* text_ = nullptr;
    void* data_ = nullptr;
    std::size_t size_ = 0;
};

// Appends to a string that may hold private-key material. A string that grows frees its old buffer, so the
// growth is done here: the old buffer is overwritten before it is freed.
inline void append_cleansing(std::string& text, const char* data, std::size_t size) {
    if (text.capacity() - text.size() < size) {
        std::string larger;
        larger.reserve(std::max(text.capacity() * 2, text.size() + size));
        larger.append(text);
        cleanse(text);
        text = std::move(larger);
    }
    text.append(data, size);
}

inline std::uint32_t read(const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes,
                          std::string& path) {
    if (path.empty()) return 0;
    if (!capabilities.fs) return host_error::capability_denied;
    if (!usable_text(path)) return host_error::invalid_input;
#ifdef _WIN32
    const auto separator = [](char c) { return c == '\\' || c == '/'; };
    if (path.size() >= 2 && separator(path[0]) && separator(path[1])) return host_error::invalid_input;
    if (const auto error = windows_path_error(path)) return error;
    auto wide = platform::try_to_utf16(path);
    if (!wide) return host_error::invalid_input;
    if (const auto error = resolve_local_path(*wide)) return error;
    const auto absolute = L"\\\\?\\" + *wide;
    if (!prefixes.empty()) {
        std::wstring canonical(MAX_PATH, L'\0');
        for (;;) {
            const auto size = ::GetLongPathNameW(absolute.c_str(), canonical.data(), static_cast<DWORD>(canonical.size()));
            if (!size) return host_error::from_win32(::GetLastError());
            if (size < canonical.size()) { canonical.resize(size); break; }
            canonical.resize(size);
        }
        if (const auto error = windows_name_error(std::move(canonical), prefixes)) return error;
    }
    const platform::UniqueFile file(::CreateFileW(absolute.c_str(), GENERIC_READ, share_all, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!file) return host_error::from_win32(::GetLastError());
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileType(file.get()) != FILE_TYPE_DISK) return host_error::invalid_input;
    if (!::GetFileInformationByHandle(file.get(), &info)) return host_error::from_win32(::GetLastError());
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        return host_error::invalid_input;
    if (const auto error = opened_path_error(file.get(), prefixes)) return error;
#else
    std::string candidate = path;
    if (!prefixes.empty()) {
#if !defined(__linux__) && !defined(F_GETPATH) && !(defined(__FreeBSD__) && defined(F_KINFO))
        // No descriptor-to-path facility (for example OpenBSD): the opened
        // object cannot be checked against the prefixes.
        return host_error::unsupported;
#else
        const auto resolved = resolve_path(path, true);
        if (resolved.error) return resolved.error;
        if (!path_permitted(resolved, prefixes)) return host_error::capability_denied;
        candidate = resolved.text();
#endif
    }
    // Check the kind before opening, so a FIFO or device is not opened.
    // This also preserves lookup failures such as a trailing slash on a file.
    struct stat before{};
    if (::stat(path.c_str(), &before) != 0) return host_error::from_errno(errno);
    if (!S_ISREG(before.st_mode)) return host_error::invalid_input;
    platform::UniqueFile file;
#if defined(__linux__)
    if (!prefixes.empty()) {
        // docs/runtime/NVM.md, "TLS credential files": check the object the
        // resolved name leads to now, through a handle that opens nothing,
        // and only then open that same object for reading.
        const platform::UniqueFile name(open_name(candidate));
        if (!name) return errno == ELOOP ? host_error::capability_denied : host_error::from_errno(errno);
        struct stat named{};
        if (::fstat(name.get(), &named) != 0) return host_error::from_errno(errno);
        if (!S_ISREG(named.st_mode)) return host_error::invalid_input;
        if (named.st_nlink == 0) return host_error::capability_denied;
        if (const auto error = opened_path_error(name.get(), prefixes)) return error;
        const auto handle = "/proc/self/fd/" + std::to_string(name.get());
        file = platform::UniqueFile(::open(handle.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
        if (!file) return host_error::from_errno(errno);
        struct stat info{};
        if (::fstat(file.get(), &info) != 0) return host_error::from_errno(errno);
        if (info.st_dev != named.st_dev || info.st_ino != named.st_ino) return host_error::capability_denied;
    } else
#else
    if (!prefixes.empty()) {
        // Check the kind of the resolved name itself. With O_NOFOLLOW_ANY
        // (macOS) a directory swapped between this check and the open makes
        // the open fail. With O_NOFOLLOW alone it can still redirect the
        // open; the descriptor check below then rejects the object, but it
        // has been opened (docs/runtime/NVM.md).
        struct stat resolved{};
        if (::stat(candidate.c_str(), &resolved) != 0) return host_error::from_errno(errno);
        if (!S_ISREG(resolved.st_mode)) return host_error::invalid_input;
    }
#endif
    {
        file = platform::UniqueFile(open_for_reading(candidate, !prefixes.empty()));
        // A link met under prefixes is a refusal, as on Linux.
        if (!file)
            return !prefixes.empty() && errno == ELOOP ? host_error::capability_denied : host_error::from_errno(errno);
    }
    struct stat info{};
    if (::fstat(file.get(), &info) != 0) return host_error::from_errno(errno);
    if (!S_ISREG(info.st_mode)) return host_error::invalid_input;
    if (!prefixes.empty()) {
        if (info.st_nlink == 0) return host_error::capability_denied;
        if (const auto error = opened_path_error(file.get(), prefixes)) return error;
    }
#endif
    constexpr std::size_t limit = 16 * 1024 * 1024;
    std::string bytes;
    std::array<char, 8192> buffer;
    // The file may be a private key: neither copy outlives this call uncleansed, on any path.
    const Cleansed scrub_bytes(bytes);
    const Cleansed scrub_buffer(buffer.data(), buffer.size());
    for (;;) {
        std::error_code error;
        const auto count = platform::read_some(file.get(), buffer.data(), buffer.size(), error);
        if (count < 0) {
#ifdef _WIN32
            return host_error::from_win32(static_cast<std::uint32_t>(error.value()));
#else
            return host_error::from_errno(error.value());
#endif
        }
        if (count == 0) break;
        if (static_cast<std::size_t>(count) > limit - bytes.size()) return host_error::invalid_input;
        append_cleansing(bytes, buffer.data(), static_cast<std::size_t>(count));
    }
    if (bytes.empty()) return host_error::invalid_input;
    path.swap(bytes); // The path text left in `bytes` is overwritten with it.
    return 0;
}

// Revocation (docs/runtime/NVM.md, "TLS services"): when a trust bundle holds CRLs, every certificate of a
// peer's chain below the trust anchor whose issuer has a CRL in the bundle is checked against it, and a revoked
// one fails verification. A certificate whose issuer has no CRL in the bundle is not checked. Nothing is
// fetched: no CRL distribution points, no OCSP.
inline int tolerate_missing_crl(int ok, X509_STORE_CTX* context) {
    if (!ok && X509_STORE_CTX_get_error(context) == X509_V_ERR_UNABLE_TO_GET_CRL) {
        X509_STORE_CTX_set_error(context, X509_V_OK);
        return 1;
    }
    return ok;
}

// A CRL is used only when a certificate of the same bundle signed it and it is current now (thisUpdate passed,
// nextUpdate present and not passed); any other CRL refuses the whole bundle.
inline bool usable_crl(X509_CRL* crl, const STACK_OF(X509_INFO)* entries) {
    const auto now = std::time(nullptr);
    const auto* next = X509_CRL_get0_nextUpdate(crl);
    const int issued = ASN1_TIME_cmp_time_t(X509_CRL_get0_lastUpdate(crl), now); // -2: unreadable
    if (issued == -2 || issued > 0 || !next || ASN1_TIME_cmp_time_t(next, now) <= 0) return false;
    for (int i = 0; i < sk_X509_INFO_num(entries); ++i) {
        auto* issuer = sk_X509_INFO_value(entries, i)->x509;
        if (!issuer || X509_NAME_cmp(X509_CRL_get_issuer(crl), X509_get_subject_name(issuer)) != 0) continue;
        auto* key = X509_get0_pubkey(issuer);
        if (key && X509_CRL_verify(crl, key) == 1) return true;
    }
    ERR_clear_error();
    return false;
}

inline bool trust(SSL_CTX* context, const std::string& bytes) {
    if (bytes.empty()) {
#ifdef _WIN32
        return SSL_CTX_load_verify_store(context, "org.openssl.winstore:") == 1;
#else
        return SSL_CTX_set_default_verify_paths(context) == 1;
#endif
    }
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size())), BIO_free);
    if (!bio) return false;
    auto no_password = [](char*, int, int, void*) { return 0; };
    auto* entries = PEM_X509_INFO_read_bio(bio.get(), nullptr, no_password, nullptr);
    if (!entries) return false;
    auto* store = SSL_CTX_get_cert_store(context);
    bool ok = true;
    int certificates = 0;
    int revocation_lists = 0;
    for (int i = 0; i < sk_X509_INFO_num(entries); ++i) {
        const auto* entry = sk_X509_INFO_value(entries, i);
        if (entry->x509) { ++certificates; ok = X509_STORE_add_cert(store, entry->x509) == 1 && ok; }
        if (entry->crl) {
            ++revocation_lists;
            ok = usable_crl(entry->crl, entries) && X509_STORE_add_crl(store, entry->crl) == 1 && ok;
        }
    }
    sk_X509_INFO_pop_free(entries, X509_INFO_free);
    if (ok && revocation_lists > 0) {
        ok = X509_STORE_set_flags(store, X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL) == 1;
        X509_STORE_set_verify_cb(store, tolerate_missing_crl);
    }
    return ok && certificates > 0;
}

// What every TLS and DTLS context of the providers allows (docs/runtime/NVM.md, "TLS services"): no
// renegotiation, and for TLS 1.2 (and DTLS 1.2) only ECDHE key exchange with an AEAD cipher. TLS 1.3 suites and
// the security level stay OpenSSL's defaults.
constexpr const char* tls12_cipher_list = "ECDHE+AESGCM:ECDHE+CHACHA20";

inline bool harden(SSL_CTX* context) {
    SSL_CTX_set_options(context, SSL_OP_NO_RENEGOTIATION);
    return SSL_CTX_set_cipher_list(context, tls12_cipher_list) == 1;
}

inline bool identity(SSL_CTX* context, const std::string& certificate, const std::string& key) {
    std::unique_ptr<BIO, decltype(&BIO_free)> certs(BIO_new_mem_buf(certificate.data(), static_cast<int>(certificate.size())), BIO_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> keys(BIO_new_mem_buf(key.data(), static_cast<int>(key.size())), BIO_free);
    if (!certs || !keys) return false;
    std::unique_ptr<X509, decltype(&X509_free)> leaf(PEM_read_bio_X509_AUX(certs.get(), nullptr, nullptr, nullptr), X509_free);
    if (!leaf || SSL_CTX_use_certificate(context, leaf.get()) != 1) return false;
    while (auto* next = PEM_read_bio_X509(certs.get(), nullptr, nullptr, nullptr)) {
        if (SSL_CTX_add_extra_chain_cert(context, next) != 1) { X509_free(next); return false; }
    }
    ERR_clear_error(); // The final PEM read reaches the end of the bundle.
    auto no_password = [](char*, int, int, void*) { return 0; };
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> private_key(
        PEM_read_bio_PrivateKey(keys.get(), nullptr, no_password, nullptr), EVP_PKEY_free);
    return private_key && SSL_CTX_use_PrivateKey(context, private_key.get()) == 1 && SSL_CTX_check_private_key(context) == 1;
}

inline bool client_names(SSL_CTX* context, const std::string& bytes) {
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size())), BIO_free);
    auto* names = sk_X509_NAME_new_null();
    if (!bio || !names) { sk_X509_NAME_free(names); return false; }
    while (auto* cert = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr)) {
        auto* name = X509_NAME_dup(X509_get_subject_name(cert));
        X509_free(cert);
        if (!name || !sk_X509_NAME_push(names, name)) {
            X509_NAME_free(name); sk_X509_NAME_pop_free(names, X509_NAME_free); return false;
        }
    }
    ERR_clear_error();
    if (!sk_X509_NAME_num(names)) { sk_X509_NAME_free(names); return false; }
    SSL_CTX_set_client_CA_list(context, names);
    return true;
}
} // namespace neura::nvm::provider::tls_material
