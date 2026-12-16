// src/core/identifiers.cpp — see identifiers.h
#include "identifiers.h"
#include <cctype>
#include <string>

namespace funes::identifiers {

namespace {

bool is_alnum(unsigned char c) { return std::isalnum(c) != 0; }
bool is_digit(unsigned char c) { return c >= '0' && c <= '9'; }

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool local_char(unsigned char c) { return is_alnum(c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-'; }
bool domain_char(unsigned char c) { return is_alnum(c) || c == '.' || c == '-'; }

bool is_whatsapp_domain(const std::string& d) {
    return d == "s.whatsapp.net" || d == "g.us" || d == "lid" || d == "c.us";
}

bool all_digits(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) if (!is_digit(c)) return false;
    return true;
}

void add_phone(Found& out, const std::string& digits) {
    if (digits.size() < 8 || digits.size() > 15) return;
    out["phone:" + phone_key(digits)] = digits;
}

// Emails and JIDs: both are local@domain. Blanks what it read out of `rest`
// so that it is not read again as a number.
void scan_at_signs(const std::string& text, std::string& rest, Found& out) {
    for (size_t at = 0; at < text.size(); ++at) {
        if (text[at] != '@') continue;
        size_t r = at + 1;
        while (r < text.size() && domain_char(static_cast<unsigned char>(text[r]))) ++r;
        while (r > at + 1 && (text[r - 1] == '.' || text[r - 1] == '-')) --r;   // sentence punctuation
        if (r == at + 1) continue;
        const std::string domain = lower(text.substr(at + 1, r - at - 1));
        size_t l = at;

        if (is_whatsapp_domain(domain)) {
            // A JID: digits, the group id's dash, an optional ":device".
            while (l > 0 && (is_digit(static_cast<unsigned char>(text[l - 1])) || text[l - 1] == '-'
                             || text[l - 1] == ':')) --l;
            std::string local = text.substr(l, at - l);
            while (!local.empty() && !is_digit(static_cast<unsigned char>(local[0]))) { local.erase(0, 1); ++l; }
            if (const size_t colon = local.find(':'); colon != std::string::npos) local.resize(colon);
            while (!local.empty() && local.back() == '-') local.pop_back();
            std::string digits;
            for (unsigned char c : local) if (is_digit(c)) digits += static_cast<char>(c);
            if (digits.empty()) continue;
            const std::string jid = local + "@" + domain;
            out["jid:" + jid] = jid;
            // A user JID's digits are a phone number; a group's creator and a
            // LID are not one.
            if (domain == "s.whatsapp.net" || domain == "c.us") add_phone(out, digits);
        } else {
            while (l > 0 && local_char(static_cast<unsigned char>(text[l - 1]))) --l;
            std::string local = text.substr(l, at - l);
            while (!local.empty() && (local.front() == '.' || local.front() == '-')) { local.erase(0, 1); ++l; }
            while (!local.empty() && local.back() == '.') local.pop_back();
            // The domain needs a dot, and a letters-only last label of two or more.
            const size_t dot = domain.rfind('.');
            if (local.empty() || dot == std::string::npos || domain.size() - dot - 1 < 2
                || dot == 0 || domain.find("..") != std::string::npos)
                continue;
            bool alpha_tld = true;
            for (size_t i = dot + 1; i < domain.size(); ++i)
                if (!std::isalpha(static_cast<unsigned char>(domain[i]))) alpha_tld = false;
            if (!alpha_tld) continue;
            const std::string mail = lower(local) + "@" + domain;
            out["email:" + mail] = mail;
        }
        for (size_t i = l; i < r; ++i) rest[i] = ' ';
        at = r;   // keep looking after this one
    }
}

// http(s) URLs: the host, without userinfo, port or a leading "www.".
void scan_urls(const std::string& text, std::string& rest, Found& out) {
    const std::string low = lower(rest);
    for (const char* scheme : {"https://", "http://"}) {
        const std::string sch = scheme;
        for (size_t pos = low.find(sch); pos != std::string::npos; pos = low.find(sch, pos + 1)) {
            if (pos > 0 && is_alnum(static_cast<unsigned char>(low[pos - 1]))) continue;
            size_t start = pos + sch.size();
            size_t end = start;
            while (end < rest.size() && !std::isspace(static_cast<unsigned char>(rest[end]))
                   && std::string("/?#\"'<>)]}|\\").find(rest[end]) == std::string::npos) ++end;
            std::string host = low.substr(start, end - start);
            if (const size_t a = host.rfind('@'); a != std::string::npos) host = host.substr(a + 1);
            if (!host.empty() && host[0] == '[') {
                const size_t close = host.find(']');
                host = host.substr(0, close == std::string::npos ? host.size() : close + 1);
            } else if (const size_t colon = host.find(':'); colon != std::string::npos) {
                host.resize(colon);
            }
            while (!host.empty() && (host.back() == '.' || host.back() == ',' || host.back() == ';')) host.pop_back();
            if (host.rfind("www.", 0) == 0) host.erase(0, 4);
            bool ok = !host.empty() && (host.find('.') != std::string::npos || host[0] == '[' || host == "localhost");
            for (unsigned char c : host)
                if (!(is_alnum(c) || c == '.' || c == '-' || c == '[' || c == ']' || c == ':')) ok = false;
            if (ok) out["host:" + host] = host;
            for (size_t i = pos; i < end && i < rest.size(); ++i) rest[i] = ' ';
        }
    }
}

// 2026-12-24 is a date, not a number: blanked before the phone scan.
void blank_iso_dates(std::string& s) {
    for (size_t i = 0; i + 10 <= s.size(); ++i) {
        const auto d = [&](size_t k) { return is_digit(static_cast<unsigned char>(s[i + k])); };
        if (d(0) && d(1) && d(2) && d(3) && s[i + 4] == '-' && d(5) && d(6) && s[i + 7] == '-' && d(8) && d(9)
            && (i == 0 || !is_digit(static_cast<unsigned char>(s[i - 1])))
            && (i + 10 == s.size() || !is_digit(static_cast<unsigned char>(s[i + 10]))))
            for (size_t k = 0; k < 10; ++k) s[i + k] = ' ';
    }
}

// Digit runs written the ways people write a number: a leading +, groups
// separated by one space, dash or dot-free punctuation, an area code in
// parentheses.
void scan_phones(const std::string& s, Found& out) {
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const bool starts = is_digit(c) || (c == '+' && i + 1 < n && is_digit(static_cast<unsigned char>(s[i + 1])))
                            || (c == '(' && i + 1 < n && is_digit(static_cast<unsigned char>(s[i + 1])));
        if (!starts || (i > 0 && (is_alnum(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '.'
                                  || s[i - 1] == '_' || s[i - 1] == '/'))) { ++i; continue; }
        std::string digits;
        size_t j = i;
        size_t group = 0;          // digits in the group being read
        size_t last_digit_end = i;
        if (s[j] == '+' || s[j] == '(') ++j;
        while (j < n) {
            const unsigned char d = static_cast<unsigned char>(s[j]);
            if (is_digit(d)) { digits += static_cast<char>(d); ++group; ++j; last_digit_end = j; continue; }
            if ((d == ' ' || d == '-' || d == ')' || d == '(') && group > 0) {
                // A separator continues the number only if a digit group follows
                // that is short, or what came so far is only a prefix.
                size_t k = j;
                while (k < n && (s[k] == ' ' || s[k] == '-' || s[k] == '(' || s[k] == ')')) ++k;
                size_t next = 0;
                while (k + next < n && is_digit(static_cast<unsigned char>(s[k + next]))) ++next;
                if (next > 0 && (next <= 4 || digits.size() <= 5) && k - j <= 3) { j = k; group = 0; continue; }
            }
            break;
        }
        const bool glued = last_digit_end < n && std::isalpha(static_cast<unsigned char>(s[last_digit_end]));
        if (!glued) add_phone(out, digits);
        i = last_digit_end > i ? last_digit_end : i + 1;
    }
}

} // namespace

std::string phone_key(const std::string& digits) {
    return digits.size() > 10 ? digits.substr(digits.size() - 10) : digits;
}

std::string kind_of(const std::string& key) {
    for (const char* k : {"email", "phone", "jid", "host"}) {
        const std::string p = std::string(k) + ":";
        if (key.rfind(p, 0) == 0) return k;
    }
    return "";
}

Found extract(const std::string& text) {
    Found out;
    if (text.empty()) return out;
    std::string rest = text;
    scan_urls(text, rest, out);       // first: "https://user@host/" is a host, not an address
    scan_at_signs(std::string(rest), rest, out);
    blank_iso_dates(rest);
    scan_phones(rest, out);
    return out;
}

Found extract_json(const nlohmann::json& value) {
    Found out;
    if (value.is_string()) {
        out = extract(value.get<std::string>());
    } else if (value.is_number_integer() || value.is_number_unsigned()) {
        std::string digits = value.dump();
        if (!digits.empty() && digits[0] == '-') digits.erase(0, 1);
        add_phone(out, digits);
    } else if (value.is_array()) {
        for (const auto& v : value) for (auto& kv : extract_json(v)) out.insert(kv);
    } else if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it)
            for (auto& kv : extract_json(it.value())) out.insert(kv);
    }
    return out;
}

} // namespace funes::identifiers
