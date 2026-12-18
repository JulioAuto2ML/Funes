// =============================================================================
// src/core/tools/fs_guard.h — confine file paths to a workspace directory
// =============================================================================
// Shared by read_file, write_file, execute_shell (cwd), and the upload
// endpoint: every filesystem-touching tool operates inside one workspace
// root so an LLM-chosen path can't reach the rest of the machine via `..`,
// an absolute path, or a symlink.

#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace funes::fsguard {

// The directory a tool call actually operates in, given the server-wide root,
// whose call it is, and the agent's own `workspace_dir` (agents/*.yaml).
// Creates it if needed.
//
//   no override        → <root>/<user_id>
//   relative override  → <root>/<user_id>/<override>
//   absolute override  → the override, verbatim
//
// The absolute form is a deliberate escape hatch, the filesystem counterpart
// of AgentConfig::memory_scope: it opts one agent out of per-user isolation
// into a folder every account shares. Prefer a relative path, which stays
// inside the caller's own workspace.
//
// No shipped agent uses it. The one that did — a newsletter curator, in an
// extension repository — pointed at a publication working directory
// outside the Funes tree, so that one pool of harvested candidates and one set
// of issue files served the installation rather than a copy per account. The
// consequence to know before writing such an agent: every account that runs
// it reads and writes the *same* files, so two people running it the same day
// overwrite each other. Fine while one admin is the only caller; a member
// grant needs per-user ownership settled first.
//
// Lives here rather than in file_tools.cpp so read_file, write_file,
// execute_shell and the upload endpoint cannot drift apart on where a user's
// workspace is; they all resolve the same way or the confinement below is
// guarding different roots for the same request.
std::filesystem::path workspace_for(const std::filesystem::path& root,
                                    int64_t user_id,
                                    const std::string& agent_override);

// Resolves `user_path` (relative or absolute) against `workspace_dir` and
// returns the resolved absolute path only if it stays within the workspace.
// Returns std::nullopt if it would escape (via "..", a symlink, or an
// absolute path outside the workspace) or if the workspace itself doesn't
// resolve. The target does not need to exist yet (safe for write_file).
std::optional<std::filesystem::path> resolve(const std::filesystem::path& workspace_dir,
                                              const std::string& user_path);

// Opens `user_path` (relative, or absolute but inside the workspace) with
// `flags`/`mode` and returns the file descriptor, or -1 with `err` set and
// errno kept (7.37.1). Unlike resolve() this is not a check followed by a
// reopen by name: the kernel does the confinement as part of the open
// (openat2 with RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS under an O_PATH fd of
// the workspace), so a sandboxed child swapping a path component for a
// symlink between "check" and "open" cannot carry the server outside.
// Symlinks with a relative target that stays inside the workspace keep
// working (an absolute link target is refused even if inside). On a kernel without
// openat2 (ENOSYS) it falls back to an openat() walk with O_NOFOLLOW on every
// component — there *every* symlink is refused, even an inside one — and
// never to a by-name open: it fails closed.
//
// errno EXDEV or ELOOP means "outside the workspace / through a link". With
// `create_parents` and O_CREAT, missing parent directories are made one
// component at a time with mkdirat under the workspace fd (existing ones are
// opened O_DIRECTORY|O_NOFOLLOW; no symlink is followed while creating).
// The caller owns the fd and must fstat it: the open does not say what kind
// of file it got.
int open_beneath(const std::filesystem::path& workspace_dir, const std::string& user_path,
                 int flags, unsigned mode, std::string& err, bool create_parents = false);

// Where an open descriptor lives now (readlink of /proc/self/fd/N); for
// messages and for handing a path to a child. Empty if unreadable.
std::string path_of_fd(int fd);

// Server-side helpers built on open_beneath (7.37.1), for the HTTP file routes
// and write_structured. All set errno/err on failure like open_beneath.
//
// Replaces the contents of <workspace>/<user_path> (parents created): opened
// beneath with O_NOFOLLOW, must be a regular file with one link, checked
// before anything is truncated.
bool write_beneath(const std::filesystem::path& workspace_dir, const std::string& user_path,
                   const std::string& content, std::string& err);

struct DirItem {
    std::string name;
    bool is_dir = false;
    uintmax_t size = 0;
};
// Lists the directory (dot-names skipped; only directories and regular files,
// links never followed or reported). `user_path` empty means the workspace.
bool list_beneath(const std::filesystem::path& workspace_dir, const std::string& user_path,
                  std::vector<DirItem>& out, std::string& err);

// Deletes a file, a link (as a link) or a directory tree. The parent is
// opened beneath and everything is unlinkat()/openat(O_NOFOLLOW) relative to
// descriptors, so no component swapped mid-way can redirect the delete.
// Refuses the workspace root (errno EINVAL). ENOENT when nothing is there.
bool remove_beneath(const std::filesystem::path& workspace_dir, const std::string& user_path,
                    std::string& err);

// Test hook: make open_beneath behave as on a kernel without openat2.
void set_force_no_openat2(bool on);

// Writes `content` to <workspace_dir>/<folder>/<name> (folder may be empty,
// and is created if missing; both must be single path components), never
// following a symlink on the way and refusing a target that is not a plain
// file with one link (7.32.1). For writes the server makes itself — uploads —
// outside any sandbox: a link left in the workspace by the person's shell or a
// script would otherwise carry the write anywhere the server can reach.
// Returns false with `err` set when refused or failed.
bool write_confined(const std::filesystem::path& workspace_dir,
                    const std::string& folder, const std::string& name,
                    const std::string& content, std::string& err);

// <root>/<user_id>/ of a deleted account, for `funes userdel --purge`
// (7.32.2). Measures it — bytes in regular files, links counted as links and
// never followed — and with `apply` removes it. Refused, nothing touched, when
// the directory is a symlink or does not resolve to a direct child of `root`:
// a link planted by the account's own shell must not turn the purge into
// `rm -r` somewhere else. `exists` is false (and the call succeeds) when there
// is no directory.
bool purge_account_dir(const std::filesystem::path& root, int64_t user_id, bool apply,
                       uint64_t& bytes, bool& exists, std::string& err);

} // namespace funes::fsguard
