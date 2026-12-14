#include "cut_off_call.h"

#include <algorithm>

namespace funes {

size_t cut_off_part_chars(int reply_tokens) {
    const size_t chars = reply_tokens > 0 ? static_cast<size_t>(reply_tokens) * 2 : 0;
    return std::max<size_t>(1000, chars / 1000 * 1000);
}

std::string unreadable_call_message(const std::string& tool, bool cut_off,
                                    int reply_tokens) {
    if (!cut_off)
        return "Your call to " + tool + " arrived with arguments that are not a "
               "JSON object, so it did not run. Send it again with its arguments "
               "as a JSON object.";

    std::string msg =
        "Your call to " + tool + " was cut off: your reply reached its limit of " +
        std::to_string(reply_tokens) + " tokens before the arguments were "
        "finished, so the call did not run and nothing was changed. Sending "
        "the same call again will be cut off the same way.";
    const std::string part = std::to_string(cut_off_part_chars(reply_tokens));
    if (tool == "write_file")
        msg += " Write the file in parts instead: call write_file with the first "
               "part, with the same path and options you meant for the whole file, "
               "then call write_file "
               "with append=true for each next part, each part under " + part +
               " characters.";
    else
        msg += " Send less in one call: keep its arguments under " + part +
               " characters.";
    return msg;
}

} // namespace funes
