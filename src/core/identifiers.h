// =============================================================================
// src/core/identifiers.h — the destinations a text names (7.33)
// =============================================================================
// An email address, a phone number, a WhatsApp JID, a web host: the things a
// tool call sends *to*. The effects gate (effects.h) asks whether a run read
// outside content; this asks a narrower question about a run that did not —
// is the destination of this call one that only a tainted memory ever
// mentioned? (CLAUDE.md, layer 10.) Pure functions, no state, no I/O.
//
// An identifier is normalized to a *key* ("email:x@evil.com",
// "phone:1158065440", "jid:5491158065440-1605190982@g.us", "host:evil.com")
// and keeps the form it was written in for showing to the person. Conservative
// on purpose: a bare word with a dot is not a host (only a URL names one), a
// date is not a phone number, and nothing is guessed from a name. The cost of
// a miss is the gate not firing; the cost of a false hit is a proposal the
// person reads once.
// =============================================================================

#pragma once
#include "json.hpp"
#include <map>
#include <string>

namespace funes::identifiers {

// key → how it was written, normalized for display (an address lowercased, a
// number as its digits, a JID whole, a host without port or "www.").
using Found = std::map<std::string, std::string>;

// Identifiers in prose: Spanish or English, any punctuation around them.
Found extract(const std::string& text);
// extract_json: the same over every string leaf of a JSON value (keys are not read); an
// integer leaf is read as its digits, so a phone number sent as a number counts.
Found extract_json(const nlohmann::json& value);

// "email" | "phone" | "jid" | "host" for a key; "" for anything else.
std::string kind_of(const std::string& key);

// Phone numbers compare by their last ten digits when they have that many, so
// +54 9 11 5806-5440, 54 11 5806 5440 and 11 5806-5440 are one number. Fewer
// than ten digits compare whole. (Argentine mobiles carry a 9 after the
// country code that landlines do not; a number written either way is the same
// subscriber.)
std::string phone_key(const std::string& digits);

} // namespace funes::identifiers
