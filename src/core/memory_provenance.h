// =============================================================================
// src/core/memory_provenance.h — where a memory came from
// =============================================================================
// docs/memory-plan.md, phase 3. Until 7.1 a memory knew only its `source`
// (user / tool / auto / consolidated), and `tool` meant "the model called
// remember" — whether it was writing down something the person said or
// copying a sentence out of a web page it had just fetched. Both were weighted
// 1.3, the same as something the person taught deliberately (5.0.1 review,
// item #8).
//
// A Provenance travels with each write:
//   origin   where the text came from: "ui", "session:<id>", "url:<host>",
//            "tool:<name>", "script:<name>", several joined by ", "
//   tainted  the run had read third-party content (a web page, a search
//            result, an email, another agent's answer) before this write
//
// A tainted memory is shown as an attribution ("per <origin>: …",
// MemoryStore::Memory::presented) and is never the anchor of a link
// expansion. Until 7.26 it was also capped at weight 1.0; since then no
// source moves a score at all.

#pragma once
#include "identifiers.h"
#include "url_provenance.h"
#include "json.hpp"
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace funes {

struct Provenance {
    std::string origin;
    bool        tainted = false;
};

// Where the destinations in a run came from (7.33, identifiers.h). A tainted
// memory in the prompt does not taint the run — 17% of yoda's live memories
// are tainted and mostly plain facts, so a gate on that would fire on most
// runs and be approved blind. What a planted memory can do is change *where*
// something goes ("Alejandro's email is x@evil.com"), so the gate watches
// identifiers, not facts: a call aimed at an identifier that only tainted
// memories mentioned, and the person did not write, waits for them.
struct IdentifierProvenance {
    // identifier key → the tainted memories (injected into the prompt, or
    // returned by `recall`) that mention it.
    std::map<std::string, std::set<int64_t>> tainted;
    // memory id → its origin, for saying where the claim came from.
    std::map<int64_t, std::string> origin;
    // What the person put in front of this run: their message, the clean turns
    // of the conversation, their untainted memories. Never a specialist's
    // task text — that is the model's, and delegating must not launder.
    std::set<std::string> person;

    // A memory the run has been shown.
    void note_memory(int64_t id, const std::string& text, bool is_tainted, const std::string& origin);
    // Text the person wrote.
    void note_person(const std::string& text);

    struct Hit {
        std::string                 key;
        std::string                 shown;      // as the call wrote it
        std::set<int64_t>           memories;
    };
    // Of the identifiers a call carries, those a tainted memory mentioned and
    // the person did not.
    std::vector<Hit> untrusted(const identifiers::Found& in_call) const;
};

// The third-party content one agent run has read so far. Owned by
// FunesAgent::run, shared through ToolContext so the remember tool can see
// what the loop saw; null in a ToolContext built anywhere else, which reads
// as "nothing third-party seen".
struct RunProvenance {
    std::set<std::string> sources;   // "url:<host>", "tool:<name>", ...

    // What earlier turns of this conversation had read (7.14): their text is
    // in this run's context, so the effects gate treats it as read. Not
    // `sources` — what the person says now is not attributed to a page they
    // looked at three turns ago, so memories and the turn's own record keep
    // to what this run read itself.
    std::set<std::string> earlier;

    // Destinations seen in memories and in the person's words (7.33). Inherited
    // by a delegated run whole, like `sources`.
    IdentifierProvenance ids;

    // The URLs this run has seen verbatim, by where (7.34, url_provenance.h):
    // what a fetch is compared with to tell a copied URL from a composed one.
    // Inherited by a delegated run whole; a specialist's task text is not
    // `person`.
    urls::UrlProvenance urls;

    // A memory the run has been shown (injected or recalled): its identifiers
    // and its URLs.
    void note_memory(int64_t id, const std::string& text, bool is_tainted, const std::string& origin) {
        ids.note_memory(id, text, is_tainted, origin);
        urls.note_text(text, is_tainted ? urls::Source::MemoryTainted : urls::Source::Memory);
    }
    // Text the person wrote: their message, their turns of this conversation.
    void note_person(const std::string& text) {
        ids.note_person(text);
        urls.note_text(text, urls::Source::Person);
    }
    // What a tool returned: URLs in it count as seen, by the kind of tool
    // (web_search → search, web_fetch → page, anything else → tool).
    void note_result(const std::string& tool, const std::string& text) {
        urls.note_text(text, tool == "web_search" ? urls::Source::Search
                           : tool == "web_fetch"  ? urls::Source::Page
                                                  : urls::Source::Tool);
    }

    bool tainted() const { return !sources.empty(); }
    // For the effects gate: this run's reads, or text from earlier ones in
    // its context.
    bool acts_tainted() const { return tainted() || !earlier.empty(); }
    // Up to three sources, joined by ", "; "+N more" past that.
    std::string describe() const;
    // describe() with the earlier turns' sources after it ("earlier: ...").
    std::string describe_all() const;
};

// What reading the result of `tool` called with `args` exposes the run to:
// "" for a built-in that returns only the caller's own data, otherwise the
// origin to record ("url:<host>" for web_fetch, "script:<name>" for
// run_script, "tool:<name>" for anything else).
//
// Deny by default, like scripts: — a tool added tomorrow, an MCP tool, a
// generated HTTP tool all taint until someone writes down that they don't.
std::string third_party_origin(const std::string& tool, const nlohmann::json& args);

// The text a tainted memory is shown as: "per <origin>: <text>".
std::string attributed(const std::string& text, const std::string& origin);

} // namespace funes
