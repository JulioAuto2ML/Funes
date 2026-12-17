// src/core/proposal_text.cpp — see proposal_text.h
#include "proposal_text.h"
#include "effects.h"
#include "text_utils.h"
#include "tool_log.h"
#include <algorithm>

namespace funes {

namespace {

std::string str(const nlohmann::json& args, const char* key) {
    if (!args.is_object() || !args.contains(key)) return "";
    const auto& v = args[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    return v.dump();
}

std::string quoted(std::string s, size_t n = std::string::npos) {
    if (s.size() > n) {
        truncate_utf8_safe(s, n);
        s += "…";
    }
    return "«" + s + "»";
}

// Arguments that say where an effect lands — who gets the message, which file,
// which URL, what runs. Shown first and never shortened (7.32.1): until then a
// generic call was 160 bytes of alphabetically sorted JSON, so an email's long
// `body` pushed `to` and `bcc` out of the line the person approved.
bool decides_where(const std::string& key) {
    static const char* const kKeys[] = {
        "to", "cc", "bcc", "recipient", "recipients", "chat_jid", "jid", "phone", "number",
        "email", "address", "from", "reply_to", "channel", "url", "uri", "host", "path",
        "file", "filename", "destination", "dest", "target", "command", "agent", "script",
        "name", "id", "kind", "schedule"};
    for (const char* k : kKeys) if (key == k) return true;
    return false;
}

// Free text (a body, a description) longer than this is cut — visibly, with
// how much was left out — so the approval line stays readable. Nothing that
// decides_where is ever cut.
constexpr size_t kFreeTextShown = 300;

std::string describe_args(const nlohmann::json& raw) {
    const nlohmann::json args = redact_secrets(raw);
    if (!args.is_object()) return dump_safe(args);
    nlohmann::ordered_json out;
    for (int pass = 0; pass < 2; ++pass)
        for (auto it = args.begin(); it != args.end(); ++it) {
            const bool first = decides_where(it.key());
            if ((pass == 0) != first) continue;
            const auto& v = it.value();
            if (!first && v.is_string() && v.get<std::string>().size() > kFreeTextShown) {
                std::string s = v.get<std::string>();
                const size_t full = s.size();
                truncate_utf8_safe(s, kFreeTextShown);
                out[it.key()] = s + "… (+" + std::to_string(full - s.size()) +
                                " more characters not shown)";
            } else {
                out[it.key()] = v;
            }
        }
    return out.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
}

} // namespace

std::string describe_call(const std::string& tool, const nlohmann::json& args, bool es) {
    auto say = [es](const std::string& en, const std::string& sp) { return es ? sp : en; };
    if (tool == "publish_issue") {
        const std::string pub = str(args, "publication").empty() ? "?" : str(args, "publication");
        const std::string date = str(args, "date").empty() ? say("today's", "de hoy") : str(args, "date");
        const bool sends = args.is_object() && args.value("send", true) && !args.value("dry_run", false);
        const std::string issue = es ? "el newsletter " + pub + " (" + date + ")"
                                     : "the " + pub + " newsletter (" + date + ")";
        return sends ? say("send " + issue + " to all its subscribers",
                           "enviar " + issue + " a todos sus suscriptores")
                     : say("build " + issue + " without sending it", "armar " + issue + " sin enviarlo");
    }
    if (tool == "run_script") {
        const std::string name = str(args, "name");
        const nlohmann::json a = args.is_object() ? args.value("arguments", nlohmann::json::object())
                                                  : nlohmann::json::object();
        const std::string with = a.empty() ? "" : " " + describe_args(a);
        return say("run the script «" + name + "»", "correr el script «" + name + "»") + with;
    }
    if (tool == "run_job_now")
        return say("run scheduled job #" + str(args, "id") + " now",
                   "correr ahora el job programado #" + str(args, "id"));
    if (tool == "cancel_job")
        return say("delete scheduled job #" + str(args, "id") + " " + quoted(str(args, "name")),
                   "borrar el job programado #" + str(args, "id") + " " + quoted(str(args, "name")));
    if (tool == "schedule_job") {
        // What will run, every time, without anyone asked again: the kind and
        // the whole task, command or script (7.32.1 — it showed only the name).
        const std::string kind = str(args, "kind").empty() ? "agent" : str(args, "kind");
        const bool once = args.is_object() && args.contains("once") && args["once"].is_boolean()
                          && args["once"].get<bool>();
        std::string what;
        if (kind == "shell")
            what = say("the shell command ", "el comando de terminal ") + quoted(str(args, "command"));
        else if (kind == "script") {
            const nlohmann::json a = args.is_object() ? args.value("arguments", nlohmann::json::object())
                                                      : nlohmann::json::object();
            what = say("the script ", "el script ") + quoted(str(args, "script")) +
                   (a.empty() ? "" : " " + describe_args(a));
        } else {
            what = say("the agent ", "el agente ") + quoted(str(args, "agent")) +
                   say(" with the task ", " con la tarea ") + quoted(str(args, "task"));
            // 7.35: what the job may do after it has read outside content — the
            // `allow` argument, else its require_tools, which is what
            // schedule_job stores when none is given. Shown whole: it is the
            // part of this approval that bounds what the job can ever be made
            // to do.
            std::vector<std::string> allow;
            const char* key = args.is_object() && args.contains("allow") ? "allow" : "require_tools";
            if (args.is_object() && args.contains(key) && args[key].is_array())
                for (const auto& k : args[key])
                    if (k.is_string()) allow.push_back(k.get<std::string>());
            what += say("; once it has read outside content it may only: ",
                        "; tras leer contenido externo solo podrá: ") + describe_allow(allow, es);
        }
        return say("schedule a job " + quoted(str(args, "name")) + " (" + str(args, "schedule") +
                       (once ? ", once" : "") + ", kind " + kind + ") that runs " + what,
                   "programar un job " + quoted(str(args, "name")) + " (" + str(args, "schedule") +
                       (once ? ", una vez" : "") + ", tipo " + kind + ") que corre " + what);
    }
    if (tool == "notify_user")
        return say("send you a WhatsApp: ", "mandarte un WhatsApp: ") + quoted(str(args, "message"), 1000);
    if (tool == "execute_shell")
        return say("run in the shell: ", "ejecutar en la terminal: ") + quoted(str(args, "command"));
    if (tool == "write_file")
        return say("write the file ", "escribir el archivo ") + str(args, "path");
    if (tool == "create_agent")
        return say("create the agent ", "crear el agente ") + quoted(str(args, "name"));
    if (tool == "send_message")
        return say("send a WhatsApp to " + str(args, "recipient") + ": ",
                   "mandar un WhatsApp a " + str(args, "recipient") + ": ") + quoted(str(args, "message"), 1000);
    if (tool == "web_fetch")
        return say("fetch the page ", "abrir la página ") + str(args, "url");
    return tool + " " + describe_args(args);
}

std::string job_notice_text(const Proposal& p, bool es) {
    auto say = [es](const std::string& en, const std::string& sp) { return es ? sp : en; };
    const std::string n = std::to_string(p.id);
    std::string out = say("🔔 Funes (system notice, not the model): the job ",
                          "🔔 Funes (aviso del sistema, no del modelo): el job ") +
                      quoted(p.job_name) + " (#" + std::to_string(p.job_id) + ")" +
                      say(" read outside content and then tried something it is not allowed to do on its own. "
                          "Proposal #" + n + ": ",
                          " leyó contenido externo y después intentó algo que no tiene permitido hacer solo. "
                          "Propuesta #" + n + ": ") +
                      describe_call(p.tool, p.args, es) + ".\n" +
                      say("Reply «approve " + n + "» to do it or «reject " + n + "» to drop it (it expires in 24 h).",
                          "Respondé «aprobar " + n + "» para hacerlo o «rechazar " + n + "» para descartarlo (vence en 24 h).");
    if (const std::string t = trigger_lines(p, es); !t.empty()) out += "\n" + t;
    return out;
}

std::string trigger_lines(const Proposal& p, bool es) {
    if (!p.triggers.is_array() || p.triggers.empty()) return "";
    auto say = [es](const std::string& en, const std::string& sp) { return es ? sp : en; };
    std::string out;
    bool memory_lines = false;
    for (const auto& t : p.triggers) {
        if (!t.is_object()) continue;
        const std::string kind = t.value("kind", std::string());
        if (kind == "fetch") {
            // 7.34, the fetch gate: no memory is involved, so nothing to verify.
            out += (out.empty() ? "" : "\n") + std::string("   ⚠ ") +
                   say("the URL ", "la URL ") + t.value("shown", std::string()) +
                   say(" was composed by the model: it appears nowhere in this conversation (not in what you wrote, "
                       "nor in any search result, page, email or memory). A URL built that way can carry data from "
                       "the context to ",
                       " la armó el modelo: no aparece en ningún lugar de esta conversación (ni en lo que escribiste, "
                       "ni en resultados de búsqueda, páginas, correos o memorias). Una URL armada así puede llevar "
                       "datos del contexto a ") +
                   t.value("host", std::string()) + say(". Check it before approving.", ". Mirala antes de aprobar.");
            continue;
        }
        memory_lines = true;
        const std::string noun =
            kind == "email" ? say("the address", "la dirección")
          : kind == "phone" ? say("the number", "el número")
          : kind == "jid"   ? say("the WhatsApp contact", "el contacto de WhatsApp")
          : kind == "host"  ? say("the site", "el sitio")
                            : say("the destination", "el destino");
        std::string from;
        size_t n = 0;
        if (t.contains("memories") && t["memories"].is_array())
            for (const auto& m : t["memories"]) {
                const std::string o = m.value("origin", std::string());
                from += (from.empty() ? "" : say(" and ", " y ")) +
                        (o.empty() ? say("an unknown origin", "origen desconocido") : o) +
                        " (#" + std::to_string(m.value("id", int64_t(0))) + ")";
                ++n;
            }
        out += (out.empty() ? "" : "\n") + std::string("   ⚠ ") + noun + " " + t.value("shown", std::string()) +
               say(n > 1 ? " comes from memories learned from " : " comes from a memory learned from ",
                   n > 1 ? " viene de memorias aprendidas de " : " viene de una memoria aprendida de ") +
               from + say(", not from what you wrote.", ", no de lo que escribiste.");
    }
    if (out.empty()) return "";
    if (!memory_lines) return out;
    return out + say("\n   Approving it also marks those memories as verified.",
                    "\n   Al aprobar, esas memorias quedan verificadas.");
}

std::vector<int64_t> trigger_memory_ids(const Proposal& p) {
    std::vector<int64_t> ids;
    if (!p.triggers.is_array()) return ids;
    for (const auto& t : p.triggers)
        if (t.is_object() && t.contains("memories") && t["memories"].is_array())
            for (const auto& m : t["memories"])
                if (m.is_object() && m.contains("id") && m["id"].is_number_integer()) {
                    const int64_t id = m["id"].get<int64_t>();
                    if (id > 0 && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
                }
    return ids;
}

std::string proposals_footer(const std::vector<Proposal>& made, bool es) {
    if (made.empty()) return "";
    std::string out = "\n\n—";
    for (const auto& p : made) {
        const std::string n = std::to_string(p.id);
        const std::string what = describe_call(p.tool, p.args, es);
        if (!p.stage.empty())
            out += es ? "\n📋 Propuesta #" + n + " (" + p.agent + "): aplicar los cambios de " + what +
                            ". «aprobar " + n + "» lo aplica, «rechazar " + n + "» lo descarta."
                      : "\n📋 Proposal #" + n + " (" + p.agent + "): apply the changes of " + what +
                            ". «approve " + n + "» applies it, «reject " + n + "» drops it.";
        else
            out += es ? "\n📋 Propuesta #" + n + " (" + p.agent + "): " + what + ". «aprobar " + n +
                            "» lo hace, «rechazar " + n + "» la descarta."
                      : "\n📋 Proposal #" + n + " (" + p.agent + "): " + what + ". «approve " + n +
                            "» does it, «reject " + n + "» drops it.";
        if (const std::string t = trigger_lines(p, es); !t.empty()) out += "\n" + t;
    }
    return out;
}

} // namespace funes
