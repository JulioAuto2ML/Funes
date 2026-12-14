#pragma once
// A tool call whose arguments did not arrive (ToolCall::unreadable,
// llm_client.h) is answered by the agent loop, not dispatched.
//
// 2026-12-14: asked to rewrite an ~11 KB report, funes put the whole file in
// one write_file call. Its replies stop at context_limit/4 tokens (4096); ten
// of them stopped there, each six minutes long, each mid-argument. The client
// dropped the broken JSON, the tool said "Missing 'path' argument", and the
// model, never told why, tried the same thing again until write_file was
// withdrawn — then told the person its writing tools "weren't arriving".
//
// So the model is told what happened and what to do instead: for write_file,
// write in parts with append=true, each small enough to fit in one reply.
#include <cstddef>
#include <string>

namespace funes {

// Characters of argument text that safely fit in a reply of `reply_tokens`:
// two per token, under the ~2.7 a Spanish markdown file costs once escaped
// into JSON. Never below 1000.
size_t cut_off_part_chars(int reply_tokens);

// The tool result an unreadable call gets. `cut_off`: the reply hit its
// token limit (CompletionResponse::cut_off); otherwise the arguments were
// simply not a JSON object.
std::string unreadable_call_message(const std::string& tool, bool cut_off,
                                    int reply_tokens);

} // namespace funes
