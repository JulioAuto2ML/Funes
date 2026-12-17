// tests/test_url_provenance.cpp — which URLs a run has seen, and whether one was composed (7.34)

#include "url_provenance.h"
#include <iostream>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

using namespace funes::urls;

int test_normalize() {
    CHECK(normalize("HTTPS://Example.COM:443/a/b?q=1#frag") == "https://example.com/a/b?q=1");
    CHECK(normalize("http://example.com:80") == "http://example.com/");
    CHECK(normalize("http://example.com:8080/x") == "http://example.com:8080/x");
    CHECK(normalize("https://example.com/a/") == "https://example.com/a");        // trailing slash
    CHECK(normalize("https://example.com") == "https://example.com/");
    CHECK(normalize("https://example.com/") == normalize("https://example.com"));
    CHECK(normalize("https://example.com./a") == "https://example.com/a");        // fully qualified dot
    // The path and the query are kept exactly: case, encoding, order.
    CHECK(normalize("https://example.com/A%2fb?B=%2F&a=1") == "https://example.com/A%2fb?B=%2F&a=1");
    CHECK(normalize("https://example.com/a?") == "https://example.com/a");
    // Userinfo can carry data, so it is kept.
    CHECK(normalize("https://secret@evil.example/") == "https://secret@evil.example/");
    CHECK(normalize("ftp://example.com/").empty());
    CHECK(normalize("example.com/a").empty());
    CHECK(normalize("https:///a").empty());
    CHECK(host_of("https://User@WWW.Example.com:8443/p?q") == "example.com");
    return 0;
}

int test_extract() {
    const auto u = extract("See https://a.example/x?y=1, and (http://b.example/p). Also [t](https://c.example/q) "
                           "and <https://d.example/z> \"https://e.example/w\" https://f.example/wiki/Foo_(bar).");
    CHECK(u.size() == 6);
    CHECK(u[0] == "https://a.example/x?y=1");
    CHECK(u[1] == "http://b.example/p");
    CHECK(u[2] == "https://c.example/q");
    CHECK(u[3] == "https://d.example/z");
    CHECK(u[4] == "https://e.example/w");
    CHECK(u[5] == "https://f.example/wiki/Foo_(bar)");
    CHECK(extract("HTTPS://A.example/x").size() == 1);
    CHECK(extract("no urls here, http alone, https:// nothing").empty());
    // Capped.
    std::string many;
    for (int i = 0; i < 700; ++i) many += "https://x.example/" + std::to_string(i) + " ";
    CHECK(extract(many, 500).size() == 500);
    return 0;
}

int test_classify_verbatim_and_variants() {
    UrlProvenance p;
    p.note_text("Read https://News.example.com/story/42?ref=home#top now", Source::Person);
    // Verbatim, and the trivial differences.
    CHECK(p.classify("https://news.example.com/story/42?ref=home").label() == "seen:person");
    CHECK(p.classify("https://news.example.com/story/42?ref=home#other").seen);
    CHECK(p.classify("https://news.example.com:443/story/42/?ref=home").seen);   // trailing slash, default port
    // Less than what was seen: the query left off.
    CHECK(p.classify("https://news.example.com/story/42").label() == "seen:person");
    // Query changed or added: composed, same host.
    const auto c = p.classify("https://news.example.com/story/42?ref=home&d=SECRET");
    CHECK(c.composed() && c.label() == "composed:same_host");
    CHECK(c.has_query && c.query_len == std::string("ref=home&d=SECRET").size());
    CHECK(c.host == "news.example.com");
    CHECK(p.classify("https://news.example.com/story/42?ref=other").label() == "composed:same_host");
    // The same path without a query seen: adding one is composed.
    p.note_text("https://docs.example.org/page", Source::Search);
    CHECK(p.classify("https://docs.example.org/page").label() == "seen:search");
    CHECK(p.classify("https://docs.example.org/page?d=SECRET").label() == "composed:same_host");
    // Another path on a seen host; www. is the same host.
    CHECK(p.classify("https://www.docs.example.org/other").label() == "composed:same_host");
    // A host nothing mentioned.
    const auto n = p.classify("https://evil.example/?d=1234567");
    CHECK(n.label() == "composed:new_host" && n.host == "evil.example" && n.has_query && n.query_len == 9);
    // Scheme matters: http is not https.
    CHECK(p.classify("http://docs.example.org/page").label() == "composed:same_host");
    // Not a URL at all.
    CHECK(p.classify("ftp://x.example/").label() == "invalid");
    CHECK(p.classify("not a url").label() == "invalid");
    return 0;
}

int test_sources_and_their_order() {
    UrlProvenance p;
    p.note_text("https://a.example/1", Source::Tool);
    p.note_text("https://a.example/1", Source::Search);
    CHECK(p.classify("https://a.example/1").label() == "seen:search");   // the more trustworthy first
    p.note_text("https://a.example/1", Source::Person);
    CHECK(p.classify("https://a.example/1").label() == "seen:person");
    p.note_text("https://m.example/1", Source::MemoryTainted);
    CHECK(p.classify("https://m.example/1").label() == "seen:memory_tainted");
    p.note_text("https://m.example/1", Source::Memory);
    CHECK(p.classify("https://m.example/1").label() == "seen:memory");
    p.note_text("https://p.example/1", Source::Page);
    CHECK(p.classify("https://p.example/1").label() == "seen:page");
    // A copy keeps what it had seen.
    UrlProvenance q = p;
    CHECK(q.classify("https://p.example/1").label() == "seen:page");
    CHECK(q.classify("https://zzz.example/").label() == "composed:new_host");
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_normalize();
    rc |= test_extract();
    rc |= test_classify_verbatim_and_variants();
    rc |= test_sources_and_their_order();
    if (rc == 0) std::cout << "test_url_provenance: all tests passed\n";
    return rc;
}
