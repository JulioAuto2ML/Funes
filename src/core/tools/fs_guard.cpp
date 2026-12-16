// =============================================================================
// src/core/tools/fs_guard.cpp — confine file paths to a workspace directory
// =============================================================================

#include "fs_guard.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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
