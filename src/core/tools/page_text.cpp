// =============================================================================
// src/core/tools/page_text.cpp — fetch a URL as readable text
// =============================================================================
// Moved out of web_fetch.cpp unchanged. See page_text.h for why.

#include "page_text.h"
#include "../text_utils.h"
#include "net_guard.h"
#include "bounded_fetch.h"
#include "httplib.h"
#include <algorithm>
#include <cctype>
#include <cstring>

namespace funes::web {
namespace {

using funes::net::ParsedUrl;

std::string decode_entities(std::string s) {
    static const std::pair<const char*, const char*> entities[] = {
        {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
        {"&#39;", "'"}, {"&apos;", "'"}, {"&nbsp;", " "},
    };
    for (const auto& [from, to] : entities) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, std::strlen(from), to);
            pos += std::strlen(to);
        }
    }
    return s;
}

// Tags whose closing tag should become a newline (paragraph/line breaks);
// everything else collapses to a space, matching typical reading flow.
bool is_block_close_tag(const std::string& lower, size_t name_start, size_t name_len) {
    static const char* kTags[] = {
        "p", "div", "h1", "h2", "h3", "h4", "h5", "h6", "li", "tr", "section", "article"
    };
    for (const char* t : kTags) {
        size_t len = std::strlen(t);
        if (name_len == len && lower.compare(name_start, len, t) == 0) return true;
    }
    return false;
}

} // namespace

// Manual scan instead of regex for anything that runs over the full (often
// 100KB+) fetched body: libstdc++'s std::regex recurses once per repetition
// for quantified subexpressions (`[\s\S]*?`, `[^>]+`, `[ \t]+`, ...), so a
// long run of matching characters — an ordinary large inline <script> block,
// not an edge case — can blow the stack and crash the whole process.
std::string html_to_text(const std::string& html) {
    std::string lower(html.size(), '\0');
    std::transform(html.begin(), html.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    std::string text;
    text.reserve(html.size());
    size_t i = 0;
    while (i < html.size()) {
        if (html[i] != '<') { text += html[i++]; continue; }

        if (lower.compare(i, 7, "<script") == 0 || lower.compare(i, 6, "<style") == 0) {
            const bool is_script = lower.compare(i, 7, "<script") == 0;
            const std::string close = is_script ? "</script>" : "</style>";
            size_t close_pos = lower.find(close, i);
            text += ' ';
            i = (close_pos == std::string::npos) ? html.size() : close_pos + close.size();
            continue;
        }

        // Boilerplate landmarks: a menu-heavy page (nav bars, site headers/
        // footers, sidebars) can otherwise push the real article text past
        // whatever excerpt window a caller keeps, leaving nothing quotable.
        // Same drop-the-content treatment as <script>/<style> above.
        {
            static const char* kBoilerplateTags[] = {"nav", "header", "footer", "aside"};
            const char* matched = nullptr;
            for (const char* tag : kBoilerplateTags) {
                size_t len = std::strlen(tag);
                if (lower.compare(i + 1, len, tag) == 0) {
                    char after = (i + 1 + len < lower.size()) ? lower[i + 1 + len] : '>';
                    if (after == '>' || after == ' ' || after == '\t' || after == '\n' || after == '/') {
                        matched = tag;
                        break;
                    }
                }
            }
            if (matched) {
                const std::string close = std::string("</") + matched + ">";
                size_t close_pos = lower.find(close, i);
                text += ' ';
                i = (close_pos == std::string::npos) ? html.size() : close_pos + close.size();
                continue;
            }
        }

        if (lower.compare(i, 3, "<br") == 0) {
            text += '\n';
            size_t gt = html.find('>', i);
            i = (gt == std::string::npos) ? html.size() : gt + 1;
            continue;
        }

        size_t gt = html.find('>', i);
        if (gt == std::string::npos) { text += html[i++]; continue; } // stray '<': literal

        size_t name_start = i + 1;
        bool closing = name_start < gt && html[name_start] == '/';
        if (closing) ++name_start;
        size_t name_end = name_start;
        while (name_end < gt && (std::isalnum(static_cast<unsigned char>(lower[name_end])) || lower[name_end] == '-'))
            ++name_end;

        text += (closing && is_block_close_tag(lower, name_start, name_end - name_start)) ? '\n' : ' ';
        i = gt + 1;
    }

    text = decode_entities(text);

    // Collapse runs of spaces/tabs to one space, and runs of 3+ newlines to two.
    std::string collapsed;
    collapsed.reserve(text.size());
    int newline_run = 0;
    for (char c : text) {
        if (c == ' ' || c == '\t') {
            if (collapsed.empty() || collapsed.back() != ' ') collapsed += ' ';
            newline_run = 0;
        } else if (c == '\n') {
            if (++newline_run <= 2) collapsed += '\n';
        } else {
            newline_run = 0;
            collapsed += c;
        }
    }

    // Trim leading/trailing whitespace on each line.
    std::string out;
    out.reserve(collapsed.size());
    size_t start = 0;
    while (start < collapsed.size()) {
        size_t end = collapsed.find('\n', start);
        if (end == std::string::npos) end = collapsed.size();
        size_t a = start, b = end;
        while (a < b && (collapsed[a] == ' ' || collapsed[a] == '\t')) ++a;
        while (b > a && (collapsed[b-1] == ' ' || collapsed[b-1] == '\t')) --b;
        if (b > a) { out.append(collapsed, a, b - a); out += '\n'; }
        start = end + 1;
    }
    return out;
}

std::string rewrite_reddit(const std::string& url) {
    static const char* kNew[] = {"://www.reddit.com", "://reddit.com"};
    for (const char* prefix : kNew) {
        size_t pos = url.find(prefix);
        if (pos != std::string::npos) {
            std::string rewritten = url.substr(0, pos) + "://old.reddit.com"
                                  + url.substr(pos + std::strlen(prefix));
            return rewritten;
        }
    }
    return url;
}

namespace {
httplib::Request get_request(const std::string& path, const httplib::Headers& headers) {
    httplib::Request req;
    req.method  = "GET";
    req.path    = path;
    req.headers = headers;
    return req;
}
} // namespace

Page fetch_readable(const std::string& url) {
    std::string effective_url = rewrite_reddit(url);

    // A real browser UA, not "Mozilla/5.0 (Funes)": the bot string drew a
    // blanket 401/403 from the WAFs in front of Reuters, WSJ, FT, NYT et al.,
    // and those are exactly the sources the newsletter harvest wants. This is
    // the same string a link-preview fetcher or feed reader sends.
    const httplib::Headers headers = {
        {"User-Agent",
         "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
         "Chrome/128.0.0.0 Safari/537.36"},
        {"Accept",
         "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
        {"Accept-Language", "en-US,en;q=0.9"},
    };

    // Redirects are followed here, not by httplib, so that every hop goes
    // through the same private-host check as the first URL. See
    // net_guard.h::resolve_location for the hole this closes.
    //
    // One byte cap and one deadline for the whole fetch, every hop included
    // (7.32.1, bounded_fetch.h): before, the body was read whole, unbounded,
    // and only each read had a timeout.
    httplib::Result res;
    std::string body;
    funes::net::ResponseLimits limits = funes::net::default_response_limits();
    ParsedUrl parsed;
    for (int hop = 0; ; ++hop) {
        if (!funes::net::parse_http_url(effective_url, parsed))
            return {"", "Invalid URL (only http:// and https:// are supported): " + effective_url};

        const funes::net::HostCheck checked = funes::net::check_host(parsed.host);
        if (checked.is_private && !funes::net::local_fetch_allowed())
            return {"", "Refusing to fetch private/loopback host '" + parsed.host +
                        "' (set FUNES_ALLOW_LOCAL_FETCH=1 to allow)"};

        // Connect to the address just judged, not to a second lookup of the
        // name (net_guard.h::pin_address).
        if (parsed.https) {
            httplib::SSLClient cli(parsed.host, parsed.port);
            funes::net::pin_address(cli, parsed.host, checked);
            cli.set_connection_timeout(10);
            cli.set_read_timeout(20);
            cli.set_follow_location(false);
            res = funes::net::send_bounded(cli, get_request(parsed.path, headers), body, limits);
        } else {
            httplib::Client cli(parsed.host, parsed.port);
            funes::net::pin_address(cli, parsed.host, checked);
            cli.set_connection_timeout(10);
            cli.set_read_timeout(20);
            cli.set_follow_location(false);
            res = funes::net::send_bounded(cli, get_request(parsed.path, headers), body, limits);
        }

        if (!res) break;
        const int st = res->status;
        const bool redirect = st == 301 || st == 302 || st == 303 || st == 307 || st == 308;
        if (!redirect) break;
        if (hop >= funes::net::kMaxRedirects)
            return {"", "Fetch failed: too many redirects for " + url};
        const std::string next =
            funes::net::resolve_location(parsed, res->get_header_value("Location"));
        if (next.empty())
            return {"", "Fetch failed: HTTP " + std::to_string(st) + " with no usable Location for " +
                        effective_url};
        effective_url = next;
    }

    if (limits.too_large)
        return {"", "Fetch failed: " + effective_url + " is larger than " +
                    std::to_string(limits.max_bytes) + " bytes (FUNES_FETCH_MAX_BYTES); not read."};
    if (limits.too_slow)
        return {"", "Fetch failed: " + effective_url + " did not finish within " +
                    std::to_string(funes::net::deadline_seconds_setting()) +
                    " seconds (FUNES_FETCH_DEADLINE_SECONDS)."};
    if (!res)
        return {"", "Fetch failed: connection error for " + effective_url};
    if (res->status != 200)
        return {"", "Fetch failed: HTTP " + std::to_string(res->status) + " for " + effective_url};

    const std::string content_type = res->get_header_value("Content-Type");
    std::string text;
    if (content_type.find("text/html") != std::string::npos || content_type.empty()) {
        text = html_to_text(body);
    } else if (content_type.find("text/") != std::string::npos
               || content_type.find("json") != std::string::npos
               || content_type.find("xml") != std::string::npos) {
        text = std::move(body);
    } else {
        return {"", "Unsupported content type '" + content_type + "' for " + effective_url};
    }

    if (!funes::looks_like_text(text))
        return {"", "Fetched " + effective_url + " but its content isn't valid UTF-8 text "
                    "(wrong charset or not actually text) — can't return it."};
    if (text.empty())
        return {"", "Fetched " + effective_url + " but extracted no text content."};

    return {std::move(text), ""};
}

} // namespace funes::web
