// src/core/url_provenance.cpp — see url_provenance.h
#include "url_provenance.h"
#include <algorithm>
#include <cctype>

namespace funes::urls {

namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

struct Parts {
    std::string scheme, userinfo, host, port, path, query;
    bool has_query = false;
    bool ok = false;
};

Parts split(const std::string& raw) {
    Parts p;
    size_t a = 0, b = raw.size();
    while (a < b && std::isspace(static_cast<unsigned char>(raw[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(raw[b - 1]))) --b;
    const std::string url = raw.substr(a, b - a);
    // A space or control character is not a URL (the fetch would refuse it
    // too): it cannot be classified, let alone matched.
    for (const unsigned char c : url)
        if (c <= 0x20 || c == 0x7f) return p;
    size_t pos;
    if (url.size() >= 8 && lower(url.substr(0, 8)) == "https://") { p.scheme = "https"; pos = 8; }
    else if (url.size() >= 7 && lower(url.substr(0, 7)) == "http://") { p.scheme = "http"; pos = 7; }
    else return p;
    const size_t auth_end = url.find_first_of("/?#", pos);
    std::string auth = url.substr(pos, auth_end == std::string::npos ? std::string::npos : auth_end - pos);
    if (const size_t at = auth.rfind('@'); at != std::string::npos) {
        p.userinfo = auth.substr(0, at);
        auth = auth.substr(at + 1);
    }
    if (!auth.empty() && auth[0] == '[') {
        const size_t close = auth.find(']');
        if (close == std::string::npos) return p;
        p.host = auth.substr(0, close + 1);
        if (close + 1 < auth.size() && auth[close + 1] == ':') p.port = auth.substr(close + 2);
    } else if (const size_t colon = auth.find(':'); colon != std::string::npos) {
        p.host = auth.substr(0, colon);
        p.port = auth.substr(colon + 1);
    } else {
        p.host = auth;
    }
    p.host = lower(p.host);
    while (!p.host.empty() && p.host.back() == '.') p.host.pop_back();
    if (p.host.empty()) return p;
    if (p.port == (p.scheme == "https" ? "443" : "80")) p.port.clear();

    std::string rest = auth_end == std::string::npos ? std::string() : url.substr(auth_end);
    if (const size_t hash = rest.find('#'); hash != std::string::npos) rest.resize(hash);
    if (const size_t q = rest.find('?'); q != std::string::npos) {
        p.query = rest.substr(q + 1);
        p.has_query = !p.query.empty();
        rest.resize(q);
    }
    if (rest.empty()) rest = "/";
    while (rest.size() > 1 && rest.back() == '/') rest.pop_back();
    p.path = rest;
    p.ok = true;
    return p;
}

std::string build(const Parts& p, bool with_query) {
    std::string out = p.scheme + "://";
    if (!p.userinfo.empty()) out += p.userinfo + "@";
    out += p.host;
    if (!p.port.empty()) out += ":" + p.port;
    out += p.path;
    if (with_query && p.has_query) out += "?" + p.query;
    return out;
}

uint8_t bit(Source s) { return static_cast<uint8_t>(1u << static_cast<int>(s)); }

std::string host_key(std::string h) {
    if (h.rfind("www.", 0) == 0) h.erase(0, 4);
    return h;
}

} // namespace

std::string normalize(const std::string& url) {
    const Parts p = split(url);
    return p.ok ? build(p, true) : std::string();
}

std::string host_of(const std::string& url) {
    const Parts p = split(url);
    return p.ok ? host_key(p.host) : std::string();
}

std::vector<std::string> extract(const std::string& text, size_t cap) {
    std::vector<std::string> out;
    const std::string low = lower(text);
    size_t pos = 0;
    while (out.size() < cap) {
        const size_t h = low.find("http", pos);
        if (h == std::string::npos) break;
        size_t scheme_len = 0;
        if (low.compare(h, 8, "https://") == 0) scheme_len = 8;
        else if (low.compare(h, 7, "http://") == 0) scheme_len = 7;
        if (!scheme_len) { pos = h + 4; continue; }
        size_t end = h + scheme_len;
        while (end < text.size()) {
            const unsigned char c = static_cast<unsigned char>(text[end]);
            if (c <= 0x20 || c == 0x7f || c == '<' || c == '>' || c == '"' || c == '\'' || c == '`' ||
                c == '\\' || c == '{' || c == '}' || c == '|' || c == '^')
                break;
            ++end;
        }
        std::string u = text.substr(h, end - h);
        // Sentence punctuation and the closer of "(url)" / "[x](url)" are not the URL.
        for (;;) {
            if (u.empty()) break;
            const char c = u.back();
            if (c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?' || c == '*') { u.pop_back(); continue; }
            if (c == ')' && std::count(u.begin(), u.end(), '(') < std::count(u.begin(), u.end(), ')')) { u.pop_back(); continue; }
            if (c == ']' && std::count(u.begin(), u.end(), '[') < std::count(u.begin(), u.end(), ']')) { u.pop_back(); continue; }
            break;
        }
        if (u.size() > scheme_len) out.push_back(std::move(u));
        pos = end > h ? end : h + 4;
    }
    return out;
}

const char* source_name(Source s) {
    switch (s) {
        case Source::Person:        return "person";
        case Source::Memory:        return "memory";
        case Source::Search:        return "search";
        case Source::Page:          return "page";
        case Source::Tool:          return "tool";
        case Source::MemoryTainted: return "memory_tainted";
    }
    return "tool";
}

std::string Classification::label() const {
    if (!valid) return "invalid";
    if (seen) return "seen:" + source;
    return same_host ? "composed:same_host" : "composed:new_host";
}

void UrlProvenance::note_url(const std::string& raw, Source source) {
    const Parts p = split(raw);
    if (!p.ok) return;
    const uint8_t b = bit(source);
    hosts_[host_key(p.host)] |= b;
    const std::string key = build(p, true);
    if (full_.size() >= kMaxUrls && !full_.count(key)) return;
    full_[key] |= b;
    if (p.has_query) bare_[build(p, false)] |= b;
}

void UrlProvenance::note_text(const std::string& text, Source source) {
    for (const auto& u : extract(text)) note_url(u, source);
}

Classification UrlProvenance::classify(const std::string& url) const {
    Classification c;
    const Parts p = split(url);
    if (!p.ok) return c;
    c.valid = true;
    c.host = host_key(p.host);
    c.has_query = p.has_query;
    c.query_len = p.query.size();

    uint8_t mask = 0;
    if (auto it = full_.find(build(p, true)); it != full_.end()) mask = it->second;
    // The same URL with the query left off says less than the one that was
    // seen, so it cannot carry more.
    else if (!p.has_query)
        if (auto it = bare_.find(build(p, false)); it != bare_.end()) mask = it->second;
    if (mask) {
        c.seen = true;
        for (int s = 0; s <= static_cast<int>(Source::MemoryTainted); ++s)
            if (mask & bit(static_cast<Source>(s))) { c.source = source_name(static_cast<Source>(s)); break; }
        return c;
    }
    c.same_host = hosts_.count(c.host) > 0;
    return c;
}

} // namespace funes::urls
