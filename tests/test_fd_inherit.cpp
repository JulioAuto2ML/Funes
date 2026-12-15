// tests/test_fd_inherit.cpp — a child gets stdin, stdout and stderr, nothing else
//
// Until 7.32.1 the pipes process_runner and the vendored MCP stdio client
// made were not close-on-exec and no child closed what it inherited, so a
// sandboxed script (any account's) started while a pooled MCP server was
// running held that server's stdin: Landlock does not look at open fds, and a
// `tools/call` written there would run as the installation — the WhatsApp
// send among them. Every child now starts with exactly 0, 1 and 2, and 0 is
// /dev/null, not the server's own stdin.

#include "agent_config.h"
#include "mcp_pool.h"
#include "tools/process_runner.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace fs = std::filesystem;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

namespace {

const fs::path kBase = fs::temp_directory_path() / ("funes_test_fd_inherit_" + std::to_string(getpid()));

// Which fds above 2 are open, without opening one to look (os.listdir would).
const char* kOpenFds =
    "import os\n"
    "def fds():\n"
    "    out = []\n"
    "    for fd in range(3, 4096):\n"
    "        try: os.fstat(fd); out.append(fd)\n"
    "        except OSError: pass\n"
    "    return ','.join(map(str, out))\n";

std::string server_script() {
    return std::string(kOpenFds) + R"py(import json, sys
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m: continue
    r = {}
    if m["method"] == "initialize":
        r = {"protocolVersion": "2024-11-05", "capabilities": {"tools": {}},
             "serverInfo": {"name": "fds", "version": "1"}}
    elif m["method"] == "tools/list":
        r = {"tools": [{"name": "fds", "description": "fds", "inputSchema": {"type": "object"}}]}
    elif m["method"] == "tools/call":
        r = {"content": [{"type": "text", "text": "[" + fds() + "]"}]}
    sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": r}) + "\n")
    sys.stdout.flush()
)py";
}

McpServerConfig server(const std::string& tag) {
    McpServerConfig srv;
    srv.name = "fds-" + tag;                       // a different key: two processes
    srv.command = "python3 " + (kBase / "server.py").string();
    srv.env = {{"TAG", tag}};
    return srv;
}

int test_children_inherit_no_fds() {
    // A pipe made the old way, without O_CLOEXEC, as any library might: the
    // child must not get it either, which is close_range's job, not pipe2's.
    int stray[2];
    CHECK(::pipe(stray) == 0);

    funes::McpPool pool(true, 600, 2);
    std::string error;
    auto first = pool.acquire(server("a"), "test", "test", error);
    CHECK(first);
    // Started while the first server's pipes are open in this process.
    auto second = pool.acquire(server("b"), "test", "test", error);
    CHECK(second);
    const std::string mcp_fds =
        second.client()->call_tool("fds")["content"][0]["text"].get<std::string>();
    std::cout << "  MCP child's fds above 2: " << mcp_fds << "\n";
    CHECK(mcp_fds == "[]");

    const auto r = funes::proc::run_argv(
        {"python3", "-c", std::string(kOpenFds) +
            "import sys\nprint('[' + fds() + ']')\n"
            "print('stdin=' + os.readlink('/proc/self/fd/0'))\n"},
        kBase, 20, 4096);
    std::cout << "  run_argv child: " << r.output;
    CHECK(r.exit_code == 0);
    CHECK(r.output.find("[]\n") == 0);
    CHECK(r.output.find("stdin=/dev/null") != std::string::npos);

    // And the shell path, the one a member's execute_shell takes.
    const auto s = funes::proc::run_shell_command("ls /proc/$$/fd | tr '\\n' ' '", kBase, 20, 4096);
    std::cout << "  shell's fds: " << s.output << "\n";
    CHECK(s.output == "0 1 2 ");

    ::close(stray[0]);
    ::close(stray[1]);
    std::cout << "  ok: a child holds 0, 1 and 2 only, while an MCP server's pipes are open here\n";
    return 0;
}

} // namespace

int main() {
    fs::create_directories(kBase);
    { std::ofstream(kBase / "server.py") << server_script(); }
    int rc = test_children_inherit_no_fds();
    std::error_code ec;
    fs::remove_all(kBase, ec);
    if (rc == 0) std::cout << "fd_inherit: all tests passed\n";
    return rc;
}
