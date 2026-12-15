// =============================================================================
// tests/test_web_fetch.cpp — web_fetch against a non-UTF-8 response
// =============================================================================
// The actual risk this guards against: a page served as text/* whose body
// isn't valid UTF-8 (wrong charset, or not really text at all) must not
// crash web_fetch or anything downstream that JSON-serializes its result.
// Spins up a real local httplib::Server rather than mocking, so this
// exercises the exact code path a real fetch would.

#include "httplib.h"
#include "tools.h"
#include "tools/net_guard.h"
#include "tools/page_text.h"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

int test_non_utf8_response_does_not_crash() {
    // web_fetch refuses loopback/private hosts by default; opt in the same
    // way a real deployment would, since the whole point here is fetching
    // from a local mock server.
    setenv("FUNES_ALLOW_LOCAL_FETCH", "1", 1);

    httplib::Server srv;
    srv.Get("/bad-charset", [](const httplib::Request&, httplib::Response& res) {
        // Latin-1 bytes (0xE9 = 'é' in Latin-1) are not valid UTF-8 on their own.
        res.set_content(std::string("Caf\xe9 con leche"), "text/plain");
    });
    srv.Get("/binary", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(std::string("\xff\xd8\xff\xe0\x00\x10JFIF", 10), "text/plain");
    });
    srv.Get("/fine", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("perfectly ordinary text", "text/plain");
    });

    const int port = srv.bind_to_any_port("127.0.0.1");
    std::thread th([&] { srv.listen_after_bind(); });
    // Give the listener a moment to actually start accepting.
    for (int i = 0; i < 50 && !srv.is_running(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // A joinable std::thread destructing on an early CHECK failure would
    // itself abort the process — make sure the server always gets torn down.
    struct ServerGuard {
        httplib::Server& srv;
        std::thread& th;
        ~ServerGuard() { srv.stop(); if (th.joinable()) th.join(); }
    } guard{srv, th};

    ToolRegistry reg;
    register_web_tools(reg);
    ToolContext ctx{"funes", "s1"};
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    // The actual assertion is as much "the process is still alive to check
    // this" as it is the specific message.
    auto bad = reg.call("web_fetch", {{"url", base + "/bad-charset"}}, ctx);
    CHECK(bad.error);
    CHECK(bad.text.find("valid UTF-8") != std::string::npos);

    auto binary = reg.call("web_fetch", {{"url", base + "/binary"}}, ctx);
    CHECK(binary.error);
    CHECK(binary.text.find("valid UTF-8") != std::string::npos);

    auto fine = reg.call("web_fetch", {{"url", base + "/fine"}}, ctx);
    CHECK(!fine.error);
    CHECK(fine.text.find("perfectly ordinary text") != std::string::npos);

    return 0;
}

// A large inline <script> block used to crash the process: html_to_text used
// std::regex with `<script[\s\S]*?</script>`, and libstdc++'s regex engine
// recurses once per repetition for quantified subexpressions, blowing the
// stack on an ordinary large script block (real pages routinely ship
// hundreds of KB of inline JS) — not a contrived adversarial input.
int test_large_inline_script_does_not_crash() {
    setenv("FUNES_ALLOW_LOCAL_FETCH", "1", 1);

    std::string big_script = "console.log('x');\n";
    while (big_script.size() < 500 * 1024) big_script += big_script;

    httplib::Server srv;
    srv.Get("/big-script", [&](const httplib::Request&, httplib::Response& res) {
        std::string body = "<html><head><script>" + big_script +
                            "</script></head><body><p>Hello world</p></body></html>";
        res.set_content(body, "text/html");
    });

    const int port = srv.bind_to_any_port("127.0.0.1");
    std::thread th([&] { srv.listen_after_bind(); });
    for (int i = 0; i < 50 && !srv.is_running(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

    struct ServerGuard {
        httplib::Server& srv;
        std::thread& th;
        ~ServerGuard() { srv.stop(); if (th.joinable()) th.join(); }
    } guard{srv, th};

    ToolRegistry reg;
    register_web_tools(reg);
    ToolContext ctx{"funes", "s1"};
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    auto res = reg.call("web_fetch", {{"url", base + "/big-script"}}, ctx);
    CHECK(!res.error);
    CHECK(res.text.find("Hello world") != std::string::npos);
    CHECK(res.text.find("console.log") == std::string::npos);

    return 0;
}

// A CNBC-style page hit this in production: a nav-heavy header pushed the
// real article text past a candidate's excerpt window entirely, leaving
// nothing quotable and forcing the model to fake "evidence" from the title.
// html_to_text dropped <script>/<style> content but not <nav>/<header>/
// <footer>/<aside> — this locks in that those four are dropped the same way.
int test_boilerplate_landmarks_are_dropped() {
    using funes::web::html_to_text;

    std::string html =
        "<html><body>"
        "<header><nav><ul><li><a href='/markets'>Markets</a></li>"
        "<li><a href='/business'>Business</a></li>"
        "<li><a href='/tech'>Tech</a></li></ul></nav></header>"
        "<article><h1>Real headline</h1>"
        "<p>The actual article text goes here.</p></article>"
        "<aside><div>Related: five other stories you might like</div></aside>"
        "<footer><p>Copyright 2026. Contact us. Privacy policy.</p></footer>"
        "</body></html>";

    std::string text = html_to_text(html);
    CHECK(text.find("Markets") == std::string::npos);
    CHECK(text.find("Business") == std::string::npos);
    CHECK(text.find("Related:") == std::string::npos);
    CHECK(text.find("Copyright") == std::string::npos);
    CHECK(text.find("Privacy policy") == std::string::npos);
    CHECK(text.find("Real headline") != std::string::npos);
    CHECK(text.find("The actual article text goes here.") != std::string::npos);

    // Tag names that merely start with one of the dropped names (e.g. a
    // hypothetical <navigation>) must not be mistaken for <nav> and eaten.
    std::string not_a_landmark =
        "<navigation>this is not a landmark tag</navigation>"
        "<asideways>neither is this</asideways>";
    std::string text2 = html_to_text(not_a_landmark);
    CHECK(text2.find("this is not a landmark tag") != std::string::npos);
    CHECK(text2.find("neither is this") != std::string::npos);

    return 0;
}

int test_reddit_url_rewrite() {
    using funes::web::rewrite_reddit;

    CHECK(rewrite_reddit("https://www.reddit.com/r/LocalLLaMA/comments/abc123/thread_title")
        == "https://old.reddit.com/r/LocalLLaMA/comments/abc123/thread_title");

    CHECK(rewrite_reddit("https://reddit.com/r/selfhosted/comments/xyz")
        == "https://old.reddit.com/r/selfhosted/comments/xyz");

    CHECK(rewrite_reddit("http://www.reddit.com/r/privacy")
        == "http://old.reddit.com/r/privacy");

    // Already old.reddit.com — no change.
    CHECK(rewrite_reddit("https://old.reddit.com/r/LocalLLaMA")
        == "https://old.reddit.com/r/LocalLLaMA");

    // Not Reddit at all — no change.
    CHECK(rewrite_reddit("https://news.ycombinator.com/item?id=123")
        == "https://news.ycombinator.com/item?id=123");

    return 0;
}

// net_guard decides on resolved addresses, not on how the host is spelled.
// Regression for the literal-matching guard that 5.0 shipped with: it stopped
// "127.0.0.1" and passed every other spelling of it.
int test_private_host_guard_resolves() {
    using funes::net::is_private_host;
    // Literals in every notation.
    CHECK(is_private_host("127.0.0.1"));
    CHECK(is_private_host("127.1"));            // inet_aton short form
    CHECK(is_private_host("2130706433"));       // decimal
    CHECK(is_private_host("0x7f000001"));       // hex
    CHECK(is_private_host("0.0.0.0"));
    CHECK(is_private_host("10.1.2.3"));
    CHECK(is_private_host("172.31.255.1"));
    CHECK(!is_private_host("172.32.0.1"));
    CHECK(is_private_host("192.168.0.9"));
    CHECK(is_private_host("169.254.169.254"));  // cloud metadata
    CHECK(is_private_host("100.64.0.1"));       // CGNAT / tailnet
    CHECK(is_private_host("[::1]"));
    CHECK(is_private_host("::1"));
    CHECK(is_private_host("[::ffff:127.0.0.1]"));
    CHECK(is_private_host("[fd00::1]"));
    CHECK(is_private_host("[fe80::1]"));
    // Names.
    CHECK(is_private_host("localhost"));
    CHECK(is_private_host("LOCALHOST."));
    CHECK(is_private_host("anything.localhost"));
    // Unresolvable: refused, not waved through.
    CHECK(is_private_host("no-such-host.invalid"));
    // Public literals pass (no DNS involved, so this holds offline).
    CHECK(!is_private_host("8.8.8.8"));
    CHECK(!is_private_host("[2001:4860:4860::8888]"));
    return 0;
}

// A redirect is a second URL the model did not choose and the server did;
// it goes through the same guard as the first.
int test_redirect_to_private_host_is_refused() {
    using funes::net::ParsedUrl;
    using funes::net::resolve_location;
    ParsedUrl base;
    funes::net::parse_http_url("https://example.com:8443/a/b/page.html?x=1", base);
    CHECK(resolve_location(base, "http://127.0.0.1:8080/") == "http://127.0.0.1:8080/");
    CHECK(resolve_location(base, "//evil.test/p") == "https://evil.test/p");
    CHECK(resolve_location(base, "/root") == "https://example.com:8443/root");
    CHECK(resolve_location(base, "next.html") == "https://example.com:8443/a/b/next.html");
    CHECK(resolve_location(base, "").empty());

    // End to end, for the manual redirect loop itself: a hop is followed, a
    // loop is cut off. The per-hop guard call cannot be exercised against a
    // local server — FUNES_ALLOW_LOCAL_FETCH is global, so the allowance that
    // lets the first hop through also lets the redirect target through — which
    // is why is_private_host and resolve_location are unit-tested above and
    // fetch_readable is read to call both on every iteration.
    setenv("FUNES_ALLOW_LOCAL_FETCH", "1", 1);
    httplib::Server srv;
    srv.Get("/loop", [](const httplib::Request&, httplib::Response& res) {
        res.set_redirect("/loop");
    });
    srv.Get("/ok", [](const httplib::Request&, httplib::Response& res) {
        res.set_redirect("/landed");
    });
    srv.Get("/landed", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("landed here", "text/plain");
    });
    const int port = srv.bind_to_any_port("127.0.0.1");
    std::thread th([&] { srv.listen_after_bind(); });
    for (int i = 0; i < 50 && !srv.is_running(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    struct ServerGuard {
        httplib::Server& srv;
        std::thread& th;
        ~ServerGuard() { srv.stop(); if (th.joinable()) th.join(); }
    } guard{srv, th};

    ToolRegistry reg;
    register_web_tools(reg);
    ToolContext ctx{"funes", "s1"};
    const std::string b = "http://127.0.0.1:" + std::to_string(port);

    auto loop = reg.call("web_fetch", {{"url", b + "/loop"}}, ctx);
    CHECK(loop.error);
    CHECK(loop.text.find("too many redirects") != std::string::npos);

    auto ok = reg.call("web_fetch", {{"url", b + "/ok"}}, ctx);
    CHECK(!ok.error);
    CHECK(ok.text.find("landed here") != std::string::npos);
    return 0;
}

// The connection goes to the address the guard judged, not to a second
// lookup of the name. "pinned.test" resolves only through the test resolver,
// which the guard uses and httplib does not: an unpinned client asks the real
// resolver, gets nothing, and the fetch fails with a connection error.
int test_connection_is_pinned_to_checked_address() {
    using funes::net::check_host;
    funes::net::set_resolver_for_testing([](const std::string& host) {
        if (host == "pinned.test") return std::vector<std::string>{"127.0.0.1"};
        if (host == "split.test")  return std::vector<std::string>{"93.184.216.34", "10.0.0.7"};
        return std::vector<std::string>{};
    });
    struct ResolverGuard { ~ResolverGuard() { funes::net::set_resolver_for_testing({}); } } rg;

    CHECK(check_host("pinned.test").is_private);
    CHECK(check_host("pinned.test").address == "127.0.0.1");
    CHECK(check_host("split.test").is_private);       // one private answer is enough
    CHECK(check_host("nowhere.test").is_private);     // unresolvable
    CHECK(check_host("nowhere.test").address.empty());

    setenv("FUNES_ALLOW_LOCAL_FETCH", "1", 1);
    httplib::Server srv;
    srv.Get("/hello", [](const httplib::Request& req, httplib::Response& res) {
        // The name still travels in the Host header; only the connect is pinned.
        res.set_content("host=" + req.get_header_value("Host"), "text/plain");
    });
    const int port = srv.bind_to_any_port("127.0.0.1");
    std::thread th([&] { srv.listen_after_bind(); });
    for (int i = 0; i < 50 && !srv.is_running(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    struct ServerGuard {
        httplib::Server& srv;
        std::thread& th;
        ~ServerGuard() { srv.stop(); if (th.joinable()) th.join(); }
    } guard{srv, th};

    ToolRegistry reg;
    register_web_tools(reg);
    ToolContext ctx{"funes", "s1"};
    auto r = reg.call("web_fetch",
                      {{"url", "http://pinned.test:" + std::to_string(port) + "/hello"}}, ctx);
    if (r.error) std::cerr << r.text << "\n";
    CHECK(!r.error);
    CHECK(r.text.find("host=pinned.test") != std::string::npos);
    return 0;
}

// 7.32.1: parse_http_url ran std::regex over the model's URL, and
// libstdc++'s regex recurses per character — a 30-40 KB path overflowed the
// stack and took the whole server down. A port too big for an int threw out
// of std::stoi. Now it is parsed by hand, the URL capped at 8 KB, the port
// 1-65535.
int test_url_parsing_is_bounded() {
    using funes::net::ParsedUrl;
    using funes::net::parse_http_url;
    ParsedUrl u;
    CHECK(parse_http_url("https://example.com:8443/a/b?x=1", u));
    CHECK(u.https && u.host == "example.com" && u.port == 8443 && u.path == "/a/b?x=1");
    CHECK(parse_http_url("http://example.com", u));
    CHECK(!u.https && u.port == 80 && u.path == "/");
    CHECK(parse_http_url("https://example.com?q=1", u) && u.path == "/?q=1");
    CHECK(parse_http_url("https://example.com/p#section", u) && u.path == "/p");   // fragment is not sent
    CHECK(!parse_http_url("ftp://example.com/", u));
    CHECK(!parse_http_url("https:///nohost", u));
    CHECK(!parse_http_url("https://example.com:0/", u));
    CHECK(!parse_http_url("https://example.com:65536/", u));
    CHECK(!parse_http_url("https://example.com:99999999999/", u));
    CHECK(!parse_http_url("https://example.com:/", u));
    CHECK(!parse_http_url("https://example.com:80x/", u));
    CHECK(!parse_http_url("https://exa mple.com/", u));
    CHECK(!parse_http_url("https://example.com/a\r\nX-Injected: 1", u));
    const std::string huge = "https://example.com/" + std::string(40000, 'a');
    CHECK(!parse_http_url(huge, u));                              // and the process is still here
    CHECK(parse_http_url("https://example.com/" + std::string(8000, 'a'), u));
    std::cout << "  ok: URLs are parsed by hand, capped, and ports checked\n";
    return 0;
}

// 7.32.1: a page that never ends (or drips) used to be read whole into
// memory before the 8 KB cut, with only per-read timeouts — a prompt-injected
// web_fetch could OOM the server or pin a worker forever.
int test_fetch_has_a_size_cap_and_a_deadline() {
    setenv("FUNES_ALLOW_LOCAL_FETCH", "1", 1);
    setenv("FUNES_FETCH_MAX_BYTES", "200000", 1);
    setenv("FUNES_FETCH_DEADLINE_SECONDS", "3", 1);
    httplib::Server srv;
    srv.Get("/endless", [](const httplib::Request&, httplib::Response& res) {
        res.set_chunked_content_provider("text/plain", [](size_t, httplib::DataSink& sink) {
            static const std::string chunk(64 * 1024, 'z');
            return sink.write(chunk.data(), chunk.size());
        });
    });
    srv.Get("/drip", [](const httplib::Request&, httplib::Response& res) {
        res.set_chunked_content_provider("text/plain", [](size_t, httplib::DataSink& sink) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            return sink.write("d", 1);
        });
    });
    const int port = srv.bind_to_any_port("127.0.0.1");
    std::thread th([&] { srv.listen_after_bind(); });
    for (int i = 0; i < 50 && !srv.is_running(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    struct ServerGuard {
        httplib::Server& srv;
        std::thread& th;
        ~ServerGuard() { srv.stop(); if (th.joinable()) th.join(); }
    } guard{srv, th};
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    auto t0 = std::chrono::steady_clock::now();
    const auto endless = funes::web::fetch_readable(base + "/endless");
    CHECK(!endless.error.empty());
    CHECK(endless.error.find("larger than") != std::string::npos);
    const auto drip = funes::web::fetch_readable(base + "/drip");
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(!drip.error.empty());
    CHECK(drip.error.find("did not finish within") != std::string::npos);
    CHECK(took < std::chrono::seconds(15));
    unsetenv("FUNES_FETCH_MAX_BYTES");
    unsetenv("FUNES_FETCH_DEADLINE_SECONDS");
    std::cout << "  ok: an endless body is cut at the cap, a dripping one at the deadline\n";
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_url_parsing_is_bounded();
    rc |= test_fetch_has_a_size_cap_and_a_deadline();
    rc |= test_non_utf8_response_does_not_crash();
    rc |= test_large_inline_script_does_not_crash();
    rc |= test_boilerplate_landmarks_are_dropped();
    rc |= test_reddit_url_rewrite();
    rc |= test_private_host_guard_resolves();
    rc |= test_redirect_to_private_host_is_refused();
    rc |= test_connection_is_pinned_to_checked_address();
    if (rc == 0) std::cout << "test_web_fetch: all tests passed\n";
    return rc;
}
