// =============================================================================
// src/core/tools/file_tools.cpp — read_file / write_file native tools
// =============================================================================
// Both are confined to one workspace directory (see fs_guard.h) — the model
// can only ever touch files under there, never the rest of the filesystem.

#include "../base64.h"
#include "../text_utils.h"
#include "../tools.h"
#include "fs_guard.h"
#include "pdf_extract.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

constexpr size_t MAX_READ_BYTES        = 64 * 1024;
constexpr size_t MAX_IMAGE_BYTES       = 6 * 1024 * 1024;  // matches the ~6 MB raw budget api.cpp allows per image
constexpr size_t MAX_WRITE_BYTES       = 256 * 1024;
constexpr int    PDF_EXTRACT_TIMEOUT_S = 15;

bool has_extension(const fs::path& p, const char* ext) {
    std::string e = p.extension().string();
    for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e == ext;
}

ToolResult extract_pdf_text(const fs::path& workspace, const fs::path& resolved) {
    funes::pdf::ExtractResult r =
        funes::pdf::extract_text(resolved, workspace, PDF_EXTRACT_TIMEOUT_S, MAX_READ_BYTES);
    if (r.ok) return {r.text_or_error, false};

    // No text layer (e.g. a scanned/photographed bill wrapped in a PDF) —
    // fall back to rendering pages as images so a vision-capable model can
    // still read them, instead of dead-ending on a text-extraction error.
    funes::pdf::RenderResult rendered = funes::pdf::render_pages_as_images(
        resolved, workspace, PDF_EXTRACT_TIMEOUT_S, /*max_pages=*/2);
    if (!rendered.ok)
        return {r.text_or_error + " Rendering fallback also failed: " + rendered.error, true};

    ToolResult out;
    out.text = "'" + resolved.string() + "' has no text layer (" + r.text_or_error +
               "). Attached " + std::to_string(rendered.pages.size()) +
               " rendered page image(s) below — read them visually instead.";
    for (auto& page : rendered.pages)
        out.images.push_back({page.mime_type, page.base64_data});
    return out;
}

// Where this call's files live: the caller's own directory under the
// server-wide root, with the agent's `workspace_dir` (agents/*.yaml) applied
// inside it. All the reasoning is in fs_guard.h — kept there so read_file,
// write_file, execute_shell and /api/upload cannot disagree about where a
// given user's workspace is.
fs::path effective_workspace(const fs::path& root, const ToolContext& ctx) {
    return funes::fsguard::workspace_for(root, ctx.user_id, ctx.workspace_dir);
}

struct Fd {
    int fd = -1;
    explicit Fd(int f) : fd(f) {}
    ~Fd() { if (fd >= 0) ::close(fd); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

// The kernel said no because the path leads outside the workspace (or through
// a link that does): the model is told "outside", not "no such file".
bool is_escape(int e) { return e == EXDEV || e == ELOOP; }

// Since 7.37.1 the file is opened once, beneath the workspace, by the kernel
// (fsguard::open_beneath), and everything below works on that descriptor. The
// old resolve()-then-reopen-by-name let a sandboxed child swap a component for
// a symlink between the check and the open.
ToolResult read_file_handler(const fs::path& default_workspace, const json& args, const ToolContext& ctx) {
    if (!args.contains("path") || !args["path"].is_string())
        return {"Missing 'path' argument", true};

    const fs::path workspace = effective_workspace(default_workspace, ctx);
    const std::string requested = args["path"].get<std::string>();
    std::string err;
    Fd file(funes::fsguard::open_beneath(workspace, requested,
                                         O_RDONLY | O_NONBLOCK, 0, err));
    if (file.fd < 0) {
        if (is_escape(errno))
            return {"Refusing to read outside the workspace (" + workspace.string() + ")", true};
        return {"Not a file: " + requested, true};
    }
    struct stat st {};
    if (::fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode))
        return {"Not a file: " + requested, true};

    std::string shown = funes::fsguard::path_of_fd(file.fd);
    if (shown.empty()) shown = requested;

    // The PDF tools run in a sandboxed child (Landlock confines it to the
    // workspace) and take a path, so this one branch hands over the name; the
    // descriptor above only proves what the name pointed at a moment ago.
    if (has_extension(fs::path(requested), ".pdf"))
        return extract_pdf_text(workspace, shown);

    std::string content;
    {
        char buf[65536];
        while (content.size() <= MAX_IMAGE_BYTES) {
            const ssize_t n = ::read(file.fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                return {"Could not open " + shown, true};
            }
            if (n == 0) break;
            content.append(buf, static_cast<size_t>(n));
        }
    }
    const uintmax_t total = static_cast<uintmax_t>(st.st_size);

    const std::string image_mime = funes::detect_image_mime(content);
    if (!image_mime.empty()) {
        if (content.size() > MAX_IMAGE_BYTES)
            return {"'" + shown + "' is too large to read as an image (" +
                    std::to_string(total) + " bytes, max " +
                    std::to_string(MAX_IMAGE_BYTES) + ")", true};
        ToolResult out;
        out.text = "Attached image below — read it visually.";
        out.images.push_back({image_mime, funes::base64_encode(content)});
        return out;
    }

    const bool was_truncated = content.size() > MAX_READ_BYTES;
    if (was_truncated) funes::truncate_utf8_safe(content, MAX_READ_BYTES);

    if (!funes::looks_like_text(content))
        return {"'" + shown + "' looks like a binary file (" +
                std::to_string(total) +
                " bytes) — read_file only supports text.", true};

    if (was_truncated) content += "\n\n[content truncated at 64 KB]";
    return {content};
}

// "report.md" -> the first of "report-2.md", "report-3.md", ... that is free,
// so the refusal below can name a concrete alternative. Asked to invent one
// itself a model reaches for "report_final_new.md", and the second request
// produces "report_final_new_v2.md".
std::string suggest_free_path(const fs::path& requested, const fs::path& resolved) {
    const std::string stem = requested.stem().string();
    const std::string ext  = requested.extension().string();
    if (stem.empty()) return {};

    std::error_code ec;
    for (int n = 2; n <= 99; ++n) {
        const std::string name = stem + "-" + std::to_string(n) + ext;
        if (!fs::exists(resolved.parent_path() / name, ec))
            return (requested.parent_path() / name).string();
    }
    return {};
}

// Cheap because it only reads when the sizes already match, and `content` is
// capped at MAX_WRITE_BYTES.
bool already_holds(int fd, uintmax_t size, const std::string& content) {
    if (size != content.size()) return false;
    std::string have(content.size(), '\0');
    size_t off = 0;
    while (off < have.size()) {
        const ssize_t n = ::pread(fd, &have[off], have.size() - off, static_cast<off_t>(off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return have == content;
}

std::string age_of(time_t mtime) {
    const auto age = static_cast<long long>(std::time(nullptr)) - static_cast<long long>(mtime);
    if (age < 0)      return {};
    if (age < 90)     return "just now";
    if (age < 5400)   return std::to_string(age / 60) + " minutes ago";
    if (age < 172800) return std::to_string(age / 3600) + " hours ago";
    return std::to_string(age / 86400) + " days ago";
}

// Overwriting is the one thing write_file does that destroys work nobody can
// get back: a workspace is not a git repository and there is no undo. So an
// existing file is never replaced on the model's own initiative — the call is
// refused the recoverable way a tool-budget refusal is, and the refusal
// carries the two choices the person actually has, one of them concrete.
//
// The sequence this exists for: "write the report" -> the user changes
// something -> "write it again". Without the guard the first version is gone
// before anyone is asked whether they wanted to keep it.
//
// Three deliberate holes. `append` destroys nothing. A byte-identical rewrite
// destroys nothing, so it answers itself instead of spending a turn asking.
// And `overwrite: true` is how the user's answer comes back — also what an
// unattended job passes, since there is nobody to ask at 03:00 and a daily
// report that refuses to write itself is worse than one that replaces
// yesterday's copy.
//
// 7.37.1: the target is opened once beneath the workspace (see read_file) and
// checked on the descriptor — a regular file with one link, as write_confined
// requires — *before* anything is truncated.
ToolResult write_file_handler(const fs::path& default_workspace, const json& args, const ToolContext& ctx) {
    if (!args.contains("path") || !args["path"].is_string())
        return {"Missing 'path' argument", true};
    if (!args.contains("content") || !args["content"].is_string())
        return {"Missing 'content' argument", true};

    const std::string content = args["content"].get<std::string>();
    if (content.size() > MAX_WRITE_BYTES)
        return {"Content too large (max 256 KB)", true};

    const std::string requested = args["path"].get<std::string>();
    const fs::path workspace = effective_workspace(default_workspace, ctx);
    const bool append    = args.value("append", false);
    const bool overwrite = args.value("overwrite", false);

    const int base = O_RDWR | O_NOFOLLOW | O_NONBLOCK | (append ? O_APPEND : 0);
    std::string err;
    Fd file(-1);
    bool existed = false;
    // Open an existing file first (so "existed" is known), else create it
    // exclusively; a race between the two gets one more round.
    for (int attempt = 0; attempt < 3 && file.fd < 0; ++attempt) {
        file.fd = funes::fsguard::open_beneath(workspace, requested, base, 0644, err);
        if (file.fd >= 0) { existed = true; break; }
        if (errno != ENOENT) break;
        file.fd = funes::fsguard::open_beneath(workspace, requested,
                                               base | O_CREAT | O_EXCL, 0644, err,
                                               /*create_parents=*/true);
        if (file.fd >= 0) break;
        if (errno != EEXIST) break;
    }
    if (file.fd < 0) {
        if (is_escape(errno))
            return {"Refusing to write outside the workspace (" + workspace.string() + ")", true};
        if (errno == EISDIR)
            return {"'" + requested + "' is a directory, not a file.", true};
        return {"Could not write " + requested + ": " + err, true};
    }

    struct stat st {};
    if (::fstat(file.fd, &st) != 0)
        return {"Could not write " + requested, true};
    if (S_ISDIR(st.st_mode))
        return {"'" + requested + "' is a directory, not a file.", true};
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1)
        return {"'" + requested + "' is not a plain file with a single link — refusing to write it.", true};

    const std::string shown = [&] {
        std::string p = funes::fsguard::path_of_fd(file.fd);
        return p.empty() ? requested : p;
    }();

    if (existed && !append && !overwrite) {
        if (already_holds(file.fd, static_cast<uintmax_t>(st.st_size), content))
            return {"'" + requested + "' already contains exactly this content — left unchanged."};

        const std::string age  = age_of(st.st_mtime);
        const std::string free = suggest_free_path(fs::path(requested), fs::path(shown));

        std::string msg = "'" + requested + "' already exists (" +
                          std::to_string(static_cast<uintmax_t>(st.st_size)) + " bytes" +
                          (age.empty() ? "" : ", modified " + age) +
                          "). Nothing was written. Ask the user which they want, then call "
                          "write_file again: replace it — same path, overwrite=true";
        msg += free.empty() ? " — or keep both, under a different path."
                            : ", or keep both — path=\"" + free + "\".";
        msg += " Do not choose for them.";
        return {msg, true};
    }

    if (!append && ::ftruncate(file.fd, 0) != 0)
        return {"Could not write " + shown + ": " + std::strerror(errno), true};
    size_t off = 0;
    while (off < content.size()) {
        const ssize_t n = ::write(file.fd, content.data() + off, content.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return {"Could not write " + shown + ": " + std::strerror(errno), true};
        }
        off += static_cast<size_t>(n);
    }

    return {(append ? std::string("Appended ") : std::string("Wrote ")) +
            std::to_string(content.size()) + " bytes to " + shown};
}

ToolResult list_files_handler(const fs::path& default_workspace, const json& args, const ToolContext& ctx) {
    const std::string dir_path = args.value("path", "");
    const fs::path workspace = effective_workspace(default_workspace, ctx);

    std::string err;
    Fd dir(funes::fsguard::open_beneath(workspace, dir_path.empty() ? "." : dir_path,
                                        O_RDONLY | O_DIRECTORY, 0, err));
    if (dir.fd < 0) {
        if (is_escape(errno))
            return {"Refusing to list outside the workspace (" + workspace.string() + ")", true};
        return {"Not a directory: " + dir_path, true};
    }
    DIR* d = ::fdopendir(dir.fd);
    if (!d) return {"Not a directory: " + dir_path, true};
    dir.fd = -1;  // fdopendir owns it now

    json entries = json::array();
    while (const dirent* de = ::readdir(d)) {
        const std::string name = de->d_name;
        if (name.empty() || name[0] == '.') continue;

        // Never followed: a link is neither a file nor a directory here.
        struct stat st {};
        if (::fstatat(::dirfd(d), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;

        json item = {{"name", name}};
        if (S_ISDIR(st.st_mode)) {
            item["type"] = "directory";
        } else if (S_ISREG(st.st_mode)) {
            item["type"] = "file";
            item["size"] = static_cast<uintmax_t>(st.st_size);
        } else {
            continue;
        }
        entries.push_back(std::move(item));
    }
    ::closedir(d);

    std::sort(entries.begin(), entries.end(), [](const json& a, const json& b) {
        if (a["type"] != b["type"]) return a["type"] == "directory";
        return a["name"] < b["name"];
    });

    if (entries.empty())
        return {dir_path.empty() ? "Workspace is empty." : ("No files in " + dir_path)};

    std::string out;
    for (const auto& e : entries) {
        if (e["type"] == "directory") {
            out += e["name"].get<std::string>() + "/\n";
        } else {
            out += e["name"].get<std::string>() + "  (" +
                   std::to_string(e["size"].get<uintmax_t>()) + " bytes)\n";
        }
    }
    return {out};
}

} // namespace

void register_file_tools(ToolRegistry& reg, const std::string& workspace_dir) {
    fs::path workspace = workspace_dir;
    std::error_code ec;
    fs::create_directories(workspace, ec);

    reg.add({
        "read_file",
        "Read a text file from this agent's workspace directory (default: " +
        workspace.string() + "; some agents are scoped to a different folder — the "
        "error message on a failed path will show which one applies). The path is "
        "relative to that workspace and can't escape it. .pdf files have their text "
        "extracted automatically (or rendered as images if they have no text layer). "
        "PNG/JPEG/GIF/WebP images are handed back for you to read visually (needs a "
        "vision-capable backend, max 6 MB). Other binary files are rejected. Text "
        "output capped at 64 KB.",
        {
            {"type", "object"},
            {"properties", {
                {"path", {{"type", "string"}, {"description", "Path relative to the workspace"}}}
            }},
            {"required", json::array({"path"})}
        },
        [workspace](const json& args, const ToolContext& ctx) {
            return read_file_handler(workspace, args, ctx);
        }
    });

    reg.add({
        "write_file",
        "Write (or append to) a text file in this agent's workspace directory (default: " +
        workspace.string() + "; some agents are scoped to a different folder — the "
        "error message on a failed path will show which one applies). Creates parent "
        "directories as needed. The path is relative to that workspace and can't escape "
        "it. Content capped at 256 KB. If the file already exists the write is refused "
        "and nothing changes on disk: ask the user whether to replace it (call again with "
        "overwrite=true) or keep both under a different path — the refusal suggests a free "
        "one. Appending and re-writing byte-identical content are never refused.",
        {
            {"type", "object"},
            {"properties", {
                {"path",      {{"type", "string"}, {"description", "Path relative to the workspace"}}},
                {"content",   {{"type", "string"}, {"description", "Text to write"}}},
                {"append",    {{"type", "boolean"}, {"description", "Append instead of overwrite (default false)"}}},
                {"overwrite", {{"type", "boolean"}, {"description",
                    "Replace the file if it already exists (default false). Only set this once the "
                    "user has said to replace it, or for unattended work that owns the file."}}}
            }},
            {"required", json::array({"path", "content"})}
        },
        [workspace](const json& args, const ToolContext& ctx) {
            return write_file_handler(workspace, args, ctx);
        }
    });

    reg.add({
        "list_files",
        "List files and subdirectories in this agent's workspace directory. "
        "Pass a relative path to list a subdirectory, or omit it to list the "
        "workspace root. Directories sort first, then files with their sizes.",
        {
            {"type", "object"},
            {"properties", {
                {"path", {{"type", "string"}, {"description",
                    "Subdirectory to list (relative to workspace). Omit for the root."}}}
            }}
        },
        [workspace](const json& args, const ToolContext& ctx) {
            return list_files_handler(workspace, args, ctx);
        }
    });
}
