// =============================================================================
// src/core/tools/fs_guard.cpp — confine file paths to a workspace directory
// =============================================================================

#include "fs_guard.h"
#include <cerrno>
#include <cstring>
#include <atomic>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace funes::fsguard {

fs::path workspace_for(const fs::path& root, int64_t user_id,
                       const std::string& agent_override) {
    // A non-positive user_id would collapse every caller into one directory,
    // which is the failure this whole function exists to prevent — so it gets
    // its own bucket rather than silently sharing user 1's files.
    const fs::path base = root / (user_id > 0 ? std::to_string(user_id)
                                              : std::string("unknown"));

    fs::path ws = base;
    if (!agent_override.empty()) {
        const fs::path given(agent_override);
        // Absolute means "this exact shared folder"; relative means "inside
        // whoever is calling". See the header for why both exist.
        ws = given.is_absolute() ? given : base / given;
    }

    std::error_code ec;
    fs::create_directories(ws, ec);
    return ws;
}

std::optional<fs::path> resolve(const fs::path& workspace_dir, const std::string& user_path) {
    if (user_path.empty()) return std::nullopt;

    std::error_code ec;
    fs::path ws = fs::weakly_canonical(workspace_dir, ec);
    if (ec) return std::nullopt;

    const fs::path given(user_path);
    fs::path candidate = given.is_absolute() ? given : workspace_dir / given;

    fs::path resolved = fs::weakly_canonical(candidate, ec);
    if (ec) return std::nullopt;

    // lexically_relative(resolved, ws) starts with ".." exactly when `resolved`
    // is not ws itself or a descendant of it — real symlink/`..` escapes are
    // caught here because weakly_canonical already resolved them above.
    const fs::path rel = resolved.lexically_relative(ws);
    if (rel.empty()) return std::nullopt;
    const std::string first = rel.begin()->string();
    if (first == "..") return std::nullopt;

    return resolved;
}

namespace {

struct Fd {
    int fd = -1;
    explicit Fd(int f) : fd(f) {}
    ~Fd() { if (fd >= 0) ::close(fd); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

bool one_component(const std::string& s) {
    return !s.empty() && s != "." && s != ".." && s.find('/') == std::string::npos
        && s.find('\0') == std::string::npos;
}

} // namespace

// ---- open_beneath (7.37.1) --------------------------------------------------

namespace {

// <linux/openat2.h> is missing on older headers; the layout is ABI.
struct FunesOpenHow {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
};
constexpr uint64_t FUNES_RESOLVE_NO_MAGICLINKS = 0x02;
constexpr uint64_t FUNES_RESOLVE_BENEATH       = 0x08;
#ifndef SYS_openat2
#define SYS_openat2 437
#endif

std::atomic<bool> g_force_no_openat2{false};

std::vector<std::string> split_components(const std::string& rel) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        const std::string c = rel.substr(i, j - i);
        if (!c.empty() && c != ".") out.push_back(c);
        i = j + 1;
    }
    return out;
}

// openat() component walk, no symlink followed anywhere. ".." is refused.
int walk_open(int rootfd, const std::string& rel, int flags, unsigned mode) {
    // No link is followed in this walk, so folding "a/../b" lexically is
    // sound; any ".." left over is an escape.
    const auto comps = split_components(fs::path(rel).lexically_normal().generic_string());
    for (const auto& c : comps)
        if (c == "..") { errno = EXDEV; return -1; }
    if (comps.empty()) return ::openat(rootfd, ".", flags | O_CLOEXEC, mode);

    int cur = ::dup(rootfd);
    if (cur < 0) return -1;
    for (size_t i = 0; i + 1 < comps.size(); ++i) {
        const int next = ::openat(cur, comps[i].c_str(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int e = errno;
        ::close(cur);
        if (next < 0) { errno = e; return -1; }
        cur = next;
    }
    const int fd = ::openat(cur, comps.back().c_str(), flags | O_NOFOLLOW | O_CLOEXEC, mode);
    const int e = errno;
    ::close(cur);
    errno = e;
    return fd;
}

int beneath_open(int rootfd, const std::string& rel, int flags, unsigned mode) {
    if (!g_force_no_openat2.load()) {
        FunesOpenHow how{};
        how.flags   = static_cast<uint64_t>(flags | O_CLOEXEC);
        how.mode    = (flags & (O_CREAT | O_TMPFILE)) ? mode : 0;
        how.resolve = FUNES_RESOLVE_BENEATH | FUNES_RESOLVE_NO_MAGICLINKS;
        const long r = ::syscall(SYS_openat2, rootfd, rel.c_str(), &how, sizeof(how));
        if (r >= 0 || errno != ENOSYS) return static_cast<int>(r);
    }
    return walk_open(rootfd, rel, flags, mode);
}

// mkdir -p of everything but the last component, never following a link.
bool make_parents(int rootfd, const std::string& rel) {
    auto comps = split_components(rel);
    for (const auto& c : comps)
        if (c == "..") { errno = EXDEV; return false; }
    if (comps.size() < 2) return true;
    int cur = ::dup(rootfd);
    if (cur < 0) return false;
    for (size_t i = 0; i + 1 < comps.size(); ++i) {
        if (::mkdirat(cur, comps[i].c_str(), 0755) != 0 && errno != EEXIST) {
            const int e = errno; ::close(cur); errno = e; return false;
        }
        const int next = ::openat(cur, comps[i].c_str(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int e = errno;
        ::close(cur);
        if (next < 0) { errno = e; return false; }
        cur = next;
    }
    ::close(cur);
    return true;
}

} // namespace

void set_force_no_openat2(bool on) { g_force_no_openat2.store(on); }

std::string path_of_fd(int fd) {
    char buf[4096];
    const std::string link = "/proc/self/fd/" + std::to_string(fd);
    const ssize_t n = ::readlink(link.c_str(), buf, sizeof(buf) - 1);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

int open_beneath(const fs::path& workspace_dir, const std::string& user_path, int flags,
                 unsigned mode, std::string& err, bool create_parents) {
    if (user_path.empty() || user_path.find('\0') != std::string::npos) {
        err = "empty or invalid path";
        errno = EINVAL;
        return -1;
    }
    std::string rel = user_path;
    if (!user_path.empty() && user_path[0] == '/') {
        // An absolute path is accepted only lexically inside the workspace;
        // whatever it names on disk is then judged by the kernel as a relative
        // path, like any other.
        std::error_code ec;
        const fs::path given = fs::path(user_path).lexically_normal();
        std::vector<fs::path> bases{fs::absolute(workspace_dir, ec).lexically_normal()};
        const fs::path canon = fs::weakly_canonical(workspace_dir, ec);
        if (!ec) bases.push_back(canon);
        bool inside = false;
        for (const auto& b : bases) {
            const fs::path r = given.lexically_relative(b);
            if (r.empty()) continue;
            if (*r.begin() == "..") continue;
            rel = r.string();
            inside = true;
            break;
        }
        if (!inside) {
            err = "path is outside the workspace";
            errno = EXDEV;
            return -1;
        }
    }

    const int rootfd = ::open(workspace_dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (rootfd < 0) {
        err = std::string("workspace: ") + std::strerror(errno);
        return -1;
    }
    int fd = beneath_open(rootfd, rel, flags, mode);
    if (fd < 0 && errno == ENOENT && create_parents && (flags & O_CREAT)) {
        if (make_parents(rootfd, rel)) fd = beneath_open(rootfd, rel, flags, mode);
    }
    const int e = errno;
    ::close(rootfd);
    if (fd < 0) {
        errno = e;
        err = std::strerror(e);
    }
    return fd;
}

bool write_beneath(const fs::path& workspace_dir, const std::string& user_path,
                   const std::string& content, std::string& err) {
    const int raw = open_beneath(workspace_dir, user_path,
                                 O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK, 0644, err,
                                 /*create_parents=*/true);
    if (raw < 0) return false;
    Fd file(raw);
    struct stat st {};
    if (::fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        err = "not a plain file with a single link";
        errno = EPERM;
        return false;
    }
    if (::ftruncate(file.fd, 0) != 0) { err = std::strerror(errno); return false; }
    size_t off = 0;
    while (off < content.size()) {
        const ssize_t n = ::write(file.fd, content.data() + off, content.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            err = std::strerror(errno);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

bool list_beneath(const fs::path& workspace_dir, const std::string& user_path,
                  std::vector<DirItem>& out, std::string& err) {
    const int raw = open_beneath(workspace_dir, user_path.empty() ? "." : user_path,
                                 O_RDONLY | O_DIRECTORY, 0, err);
    if (raw < 0) return false;
    DIR* d = ::fdopendir(raw);
    if (!d) { err = std::strerror(errno); ::close(raw); return false; }
    while (const dirent* de = ::readdir(d)) {
        const std::string name = de->d_name;
        if (name.empty() || name[0] == '.') continue;
        struct stat st {};
        if (::fstatat(::dirfd(d), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(st.st_mode)) out.push_back({name, true, 0});
        else if (S_ISREG(st.st_mode)) out.push_back({name, false, static_cast<uintmax_t>(st.st_size)});
    }
    ::closedir(d);
    return true;
}

namespace {

bool remove_tree_at(int parent, const std::string& name, std::string& err) {
    struct stat st {};
    if (::fstatat(parent, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        err = std::strerror(errno);
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (::unlinkat(parent, name.c_str(), 0) != 0) { err = std::strerror(errno); return false; }
        return true;
    }
    const int dfd = ::openat(parent, name.c_str(),
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) { err = std::strerror(errno); return false; }
    DIR* d = ::fdopendir(dfd);
    if (!d) { err = std::strerror(errno); ::close(dfd); return false; }
    std::vector<std::string> names;
    while (const dirent* de = ::readdir(d)) {
        const std::string n = de->d_name;
        if (n != "." && n != "..") names.push_back(n);
    }
    bool ok = true;
    for (const auto& n : names)
        if (!remove_tree_at(::dirfd(d), n, err)) { ok = false; break; }
    ::closedir(d);
    if (!ok) return false;
    if (::unlinkat(parent, name.c_str(), AT_REMOVEDIR) != 0) { err = std::strerror(errno); return false; }
    return true;
}

} // namespace

bool remove_beneath(const fs::path& workspace_dir, const std::string& user_path, std::string& err) {
    fs::path p = fs::path(user_path).lexically_normal();
    if (p.empty()) { err = "empty path"; errno = EINVAL; return false; }
    if (!p.has_filename()) p = p.parent_path();   // "dir/" -> "dir"
    const std::string name = p.filename().string();
    if (name.empty() || name == "." || name == "..") {
        err = "cannot delete the workspace root";
        errno = EINVAL;
        return false;
    }
    fs::path parent = p.parent_path();
    const int raw = open_beneath(workspace_dir, parent.empty() ? "." : parent.string(),
                                 O_RDONLY | O_DIRECTORY, 0, err);
    if (raw < 0) return false;
    Fd pfd(raw);
    // An absolute path naming the workspace itself has the workspace's parent
    // as its parent, which open_beneath already refused above.
    if (!remove_tree_at(pfd.fd, name, err)) return false;
    return true;
}

bool write_confined(const fs::path& workspace_dir, const std::string& folder,
                    const std::string& name, const std::string& content, std::string& err) {
    if (!one_component(name) || (!folder.empty() && !one_component(folder))) {
        err = "invalid file or folder name";
        return false;
    }
    Fd root(::open(workspace_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (root.fd < 0) { err = std::string("workspace: ") + std::strerror(errno); return false; }

    int dir_fd = root.fd;
    Fd sub(-1);
    if (!folder.empty()) {
        if (::mkdirat(root.fd, folder.c_str(), 0755) != 0 && errno != EEXIST) {
            err = std::string("could not create folder: ") + std::strerror(errno);
            return false;
        }
        // O_NOFOLLOW: a symlinked folder fails here (ELOOP/ENOTDIR).
        sub.fd = ::openat(root.fd, folder.c_str(),
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (sub.fd < 0) {
            err = "folder '" + folder + "' is not a plain directory (a link?)";
            return false;
        }
        dir_fd = sub.fd;
    }

    // No O_TRUNC yet: the file is checked before anything in it changes.
    Fd file(::openat(dir_fd, name.c_str(),
                     O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644));
    if (file.fd < 0) {
        err = "'" + name + "' cannot be written (a link?): " + std::strerror(errno);
        return false;
    }
    struct stat st {};
    if (::fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        err = "'" + name + "' is not a plain file with a single link";
        return false;
    }
    if (::ftruncate(file.fd, 0) != 0) {
        err = std::string("could not write: ") + std::strerror(errno);
        return false;
    }
    size_t off = 0;
    while (off < content.size()) {
        const ssize_t n = ::write(file.fd, content.data() + off, content.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            err = std::string("could not write: ") + std::strerror(errno);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

bool purge_account_dir(const fs::path& root, int64_t user_id, bool apply,
                       uint64_t& bytes, bool& exists, std::string& err) {
    bytes = 0;
    exists = false;
    if (user_id <= 0) { err = "not an account id"; return false; }
    std::error_code ec;
    const fs::path dir = root / std::to_string(user_id);
    const auto st = fs::symlink_status(dir, ec);
    if (ec || st.type() == fs::file_type::not_found) return true;
    exists = true;
    if (st.type() == fs::file_type::symlink) {
        err = dir.string() + " is a symlink; refusing to follow it";
        return false;
    }
    if (st.type() != fs::file_type::directory) {
        err = dir.string() + " is not a directory";
        return false;
    }
    const fs::path real_root = fs::canonical(root, ec);
    if (ec) { err = "workspace root does not resolve: " + root.string(); return false; }
    const fs::path real_dir = fs::canonical(dir, ec);
    if (ec || real_dir.parent_path() != real_root) {
        err = dir.string() + " does not resolve inside " + real_root.string();
        return false;
    }
    // recursive_directory_iterator does not descend into a linked directory
    // unless asked to, and symlink_status measures the link itself.
    for (auto it = fs::recursive_directory_iterator(real_dir, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code e2;
        const auto s2 = it->symlink_status(e2);
        if (!e2 && s2.type() == fs::file_type::regular) {
            const auto n = it->file_size(e2);
            if (!e2) bytes += n;
        }
    }
    if (!apply) return true;
    // remove_all removes a symlink inside the tree, not what it points to.
    fs::remove_all(real_dir, ec);
    if (ec) { err = "could not remove " + real_dir.string() + ": " + ec.message(); return false; }
    return true;
}

} // namespace funes::fsguard
