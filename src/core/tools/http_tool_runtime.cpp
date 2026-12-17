// =============================================================================
// src/core/tools/http_tool_runtime.cpp — runtime for LLM-scaffolded HTTP tools
// =============================================================================

#include "../funes_config.h"
#include "http_tool_runtime.h"
#include "net_guard.h"
#include "bounded_fetch.h"
#include "httplib.h"
#include <cctype>
#include <cstdlib>
#include <functional>
#include <regex>
#include <sstream>
#include <vector>

namespace funes::tools {

namespace {

constexpr size_t MAX_RESPONSE_BYTES = 8 * 1024;

std::string url_encode(const std::string& s) {
    std::ostringstream out;
    out << std::hex;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out << c;
        } else {
            out << '%' << std::uppercase;
            out.width(2); out.fill('0');
            out << static_cast<int>(c) << std::nouppercase;
        }
    }
    return out.str();
}

std::string arg_to_plain_string(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_null())   return "";
    return v.dump();  // numbers, bools, arrays, objects → their JSON text
}

// Replaces every {name} in `tmpl` where `name` matches a key in `args`,
// running each substituted value through `encode`.
std::string substitute_placeholders(const std::string& tmpl, const json& args,
                                    const std::function<std::string(const json&)>& encode) {
    static const std::regex re(R"(\{([A-Za-z_][A-Za-z0-9_]*)\})");
    std::string out;
    out.reserve(tmpl.size());
    auto begin = std::sregex_iterator(tmpl.begin(), tmpl.end(), re);
    auto end   = std::sregex_iterator();
    size_t last = 0;
    for (auto it = begin; it != end; ++it) {
        const auto& m = *it;
        out.append(tmpl, last, m.position(0) - last);
        const std::string key = m[1].str();
        out += args.contains(key) ? encode(args[key]) : "";
        last = m.position(0) + m.length(0);
    }
    out.append(tmpl, last, std::string::npos);
    return out;
}

std::string resolve_env_placeholders(const std::string& text) {
    static const std::regex re(R"(\$\{([A-Za-z_][A-Za-z0-9_]*)\})");
    std::string out;
    out.reserve(text.size());
    auto begin = std::sregex_iterator(text.begin(), text.end(), re);
    auto end   = std::sregex_iterator();
    size_t last = 0;
    for (auto it = begin; it != end; ++it) {
        const auto& m = *it;
        out.append(text, last, m.position(0) - last);
        const char* v = funes::config_value(m[1].str().c_str());
        if (v) out += v;
        last = m.position(0) + m.length(0);
    }
    out.append(text, last, std::string::npos);
    return out;
}

std::string uppercase(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

ToolResult perform_request(const std::string& method, const net::ParsedUrl& url,
                           const net::HostCheck& checked,
                           const httplib::Headers& headers, const std::string& body) {
    httplib::Result res;
    const char* content_type = "application/json";

    // Read under a cap and a deadline (7.32.1, bounded_fetch.h). Only 8 KB is
    // ever shown, so nothing past that is read: before, the whole body was
    // read into memory, unbounded, and then cut.
    httplib::Request req;
    req.method  = method;
    req.path    = url.path;
    req.headers = headers;
    if (method == "POST" || method == "PUT" || method == "PATCH") {
        req.body = body;
        req.set_header("Content-Type", content_type);
    }
    std::string received;
    net::ResponseLimits limits = net::default_response_limits();
    limits.max_bytes = MAX_RESPONSE_BYTES;

    auto run = [&](auto& cli) {
        net::pin_address(cli, url.host, checked);
        cli.set_connection_timeout(10);
        cli.set_read_timeout(20);
        // Not followed: httplib would hop to whatever host the Location
        // header names without re-running the private-host check above. An
        // API that answers a redirect is reported as the 3xx it sent.
        cli.set_follow_location(false);
        return net::send_bounded(cli, req, received, limits);
    };

    if (url.https) {
        httplib::SSLClient cli(url.host, url.port);
        res = run(cli);
    } else {
        httplib::Client cli(url.host, url.port);
        res = run(cli);
    }

    if (limits.too_slow)
        return {"HTTP request failed: no complete answer within " +
                    std::to_string(net::deadline_seconds_setting()) +
                    " seconds (FUNES_FETCH_DEADLINE_SECONDS)", /*error=*/true};
    if (limits.too_large) {
        // The response was cut where the cap stopped it; httplib reports the
        // cancelled read as an error, but the status line had arrived.
        return {std::string("HTTP response larger than 8 KB; first ") +
                    std::to_string(received.size()) + " bytes:\n" + received +
                    "\n[response truncated at 8 KB]", /*error=*/false};
    }
    if (!res)
        return {"HTTP request failed: connection error", /*error=*/true};

    std::string text = std::move(received);
    return {"HTTP " + std::to_string(res->status) + "\n" + text, res->status >= 400};
}

std::vector<RegisterFn>& generated_registry() {
    static std::vector<RegisterFn> r;
    return r;
}

} // namespace

void register_generated(RegisterFn fn) { generated_registry().push_back(fn); }

void register_all_generated_tools(ToolRegistry& reg) {
    for (auto fn : generated_registry()) fn(reg);
}

ToolResult HttpTemplateTool::operator()(const json& args, const ToolContext&) const {
    const std::string url = this->url(args);

    net::ParsedUrl parsed;
    if (!net::parse_http_url(url, parsed))
        return {"Generated tool has an invalid URL after substitution: " + url, true};

    const net::HostCheck checked = net::check_host(parsed.host);
    if (checked.is_private && !net::local_fetch_allowed())
        return {"Refusing to call private/loopback host '" + parsed.host +
                "' (set FUNES_ALLOW_LOCAL_FETCH=1 to allow)", true};

    // Secrets resolve here and ONLY here. The url above is built from
    // `args` alone and is echoed back on a parse error; the body likewise
    // carries only argument values. See the header for why widening this
    // to the URL or body would leak the operator's shared API keys.
    httplib::Headers hdrs = {{"User-Agent", "Mozilla/5.0 (Funes)"}};
    for (const auto& [name, value] : headers)
        hdrs.emplace(name, resolve_env_placeholders(value));

    std::string request_body;
    if (!body_template.empty())
        request_body = substitute_placeholders(body_template, args,
            [](const json& v) { return v.dump(); });

    return perform_request(method, parsed, checked, hdrs, request_body);
}

ToolHandler make_http_template_tool(const std::string& method,
                                    const std::string& url_template,
                                    const std::map<std::string, std::string>& headers,
                                    const std::string& body_template) {
    // A named callable, not a lambda, so the fetch gate (7.34) can find the
    // URL a call will request: std::function::target<HttpTemplateTool>().
    return HttpTemplateTool{uppercase(method), url_template, headers, body_template,
        [url_template](const json& args) {
            return substitute_placeholders(url_template, args,
                [](const json& v) { return url_encode(arg_to_plain_string(v)); });
        }};
}

} // namespace funes::tools
