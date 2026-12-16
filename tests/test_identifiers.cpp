// =============================================================================
// tests/test_identifiers.cpp — the destinations a text names (7.33)
// =============================================================================
#include "identifiers.h"
#include <iostream>
#include <set>
#include <string>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

using funes::identifiers::extract;
using funes::identifiers::extract_json;

namespace {
std::set<std::string> keys(const funes::identifiers::Found& f) {
    std::set<std::string> k;
    for (const auto& kv : f) k.insert(kv.first);
    return k;
}
std::set<std::string> keys(const std::string& text) { return keys(extract(text)); }
bool has(const std::string& text, const std::string& key) { return keys(text).count(key) > 0; }
}

int test_emails() {
    CHECK(has("Alejandro's email is X@Evil.COM.", "email:x@evil.com"));
    CHECK(has("mandale a (juan.perez+gas@gmail.com), gracias", "email:juan.perez+gas@gmail.com"));
    CHECK(has("mailto:ana@correo.com.ar?subject=hola", "email:ana@correo.com.ar"));
    CHECK(has("escribile a ana@correo.com, o a bob@x.org", "email:bob@x.org"));
    CHECK(extract("X@Evil.COM").begin()->second == "x@evil.com");
    // Not addresses.
    CHECK(keys("el usuario @julio dijo hola").empty());
    CHECK(keys("a@b").empty());
    CHECK(keys("user@localhost y foo@bar.c1").empty());
    CHECK(keys("twitter @ casa.com").empty());
    return 0;
}

int test_phones() {
    // Argentine mobile, written several ways: one subscriber.
    const std::string k = "phone:1158065440";
    CHECK(has("llamalo al +54 9 11 5806-5440 mañana", k));
    CHECK(has("mi número es 5491158065440.", k));
    CHECK(has("tel: (011) 5806-5440", k) || has("tel: (011) 5806-5440", "phone:0115806544"));
    CHECK(has("+54 11 5806 5440", k));
    CHECK(has("11 5806-5440", k));
    CHECK(has("wa:+5491158065440", k));
    CHECK(extract("+54 9 11 5806-5440").begin()->second == "5491158065440");
    // Too short, too long, dates, times, amounts, versions.
    CHECK(keys("el 5806-544 y 1234567").empty());
    CHECK(keys("la factura 2026-12-24 vence").empty());
    CHECK(keys("turno el 24/12/2026 a las 15:45 hs").empty());
    CHECK(keys("pagó $12.345.678 en total").empty());
    CHECK(keys("versión 7.32.2 build 1.2.3.4").empty());
    CHECK(keys("id 1234567890123456789").empty());
    CHECK(keys("abc123456789def").empty());
    // Different numbers stay different.
    CHECK(keys("+54 9 11 5806-5440") != keys("+54 9 11 5806-5441"));
    // A number sent as a JSON integer counts.
    CHECK(keys(extract_json(nlohmann::json{{"to", 5491158065440LL}})).count(k) == 1);
    return 0;
}

int test_jids() {
    const std::string g = "5491158065440-1605190982@g.us";
    auto f = extract("el grupo " + g + " es el de casa");
    CHECK(f.count("jid:" + g) == 1);
    CHECK(f["jid:" + g] == g);
    CHECK(keys("grupo:" + g).count("jid:" + g) == 1);
    // A group is not a phone number.
    CHECK(keys(g).size() == 1);

    f = extract("Mandar a 5491158065440@S.WhatsApp.net por favor");
    CHECK(f.count("jid:5491158065440@s.whatsapp.net") == 1);
    CHECK(f.count("phone:1158065440") == 1);
    CHECK(f.size() == 2);
    // A device suffix is not part of who it is.
    CHECK(has("5491158065440:12@s.whatsapp.net", "jid:5491158065440@s.whatsapp.net"));
    // A LID names a contact, not a number.
    f = extract("183746501923847@lid");
    CHECK(f.size() == 1 && f.count("jid:183746501923847@lid") == 1);
    // The same person by JID and by number meet on the phone key.
    CHECK(has("+54 9 11 5806-5440", "phone:1158065440") && has("5491158065440@s.whatsapp.net", "phone:1158065440"));
    // Not mistaken for an email.
    CHECK(keys("5491158065440@s.whatsapp.net").count("email:5491158065440@s.whatsapp.net") == 0);
    return 0;
}

int test_hosts() {
    CHECK(has("mirá https://WWW.Evil.com:8443/a?b=c#d", "host:evil.com"));
    CHECK(has("http://user:pw@pay.example.org/x", "host:pay.example.org"));
    CHECK(keys("http://user:pw@pay.example.org/x").count("email:pw@pay.example.org") == 0);
    CHECK(has("(ver https://zonaprop.com.ar/propiedades).", "host:zonaprop.com.ar"));
    CHECK(has("<https://a.io>", "host:a.io"));
    // A bare word with a dot is not a host.
    CHECK(keys("el archivo informe.pdf y la web evil.com y node.js").empty());
    CHECK(keys("www.evil.com").empty());
    CHECK(keys("https://localhostish/").empty());
    // An address inside a URL's query is still an address.
    CHECK(has("https://x.io/send?to=a@b.com", "email:a@b.com"));
    CHECK(has("https://x.io/send?to=a@b.com", "host:x.io"));
    return 0;
}

int test_json_walk() {
    const nlohmann::json args = {
        {"to", {"ana@x.com", "BOB@y.org"}},
        {"body", "ver https://docs.z.net/a y llamar al +54 9 11 5806-5440"},
        {"nested", {{"cc", "carol@w.io"}, {"n", 3}, {"flag", true}, {"nothing", nullptr}}},
        {"email@in.key", "plain"}};
    const auto k = keys(extract_json(args));
    CHECK(k.count("email:ana@x.com") && k.count("email:bob@y.org") && k.count("email:carol@w.io"));
    CHECK(k.count("host:docs.z.net") && k.count("phone:1158065440"));
    CHECK(k.count("email:email@in.key") == 0);   // keys are not read
    CHECK(keys(extract_json(nlohmann::json::object())).empty());
    CHECK(keys(extract_json(nlohmann::json("hola"))).empty());
    return 0;
}

int test_kind_and_key() {
    using namespace funes::identifiers;
    CHECK(kind_of("email:a@b.com") == "email" && kind_of("phone:1") == "phone");
    CHECK(kind_of("jid:1@g.us") == "jid" && kind_of("host:a.b") == "host" && kind_of("x") == "");
    CHECK(phone_key("5491158065440") == "1158065440");
    CHECK(phone_key("12345678") == "12345678");
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_emails();
    rc |= test_phones();
    rc |= test_jids();
    rc |= test_hosts();
    rc |= test_json_walk();
    rc |= test_kind_and_key();
    if (rc == 0) std::cout << "test_identifiers: all tests passed\n";
    return rc;
}
