#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include <ORGModuleServices/Modules/ModuleHost.h>

// Named commands with JSON text in and out, as BasicRenderer's br::diagnostics::ControlCommandRegistry serves them to its
// control pipe and to C# scenarios (ctx.Command). The semantics are that registry's, so a host maps one onto the other
// one to one:
// - A request is a JSON object: "command", an optional "request_id", and the command's own fields.
// - A handler returns its reply's fields, or fails with a message. The host builds the reply: the fields (an object's
//   members; another value under "result"; nothing for an empty reply) plus "ok": true, or {"ok": false, "error": message}
//   for an unknown command or a failed handler, and echoes "request_id".
// - Replies are synchronous. Work that finishes later (a capture written after the frame) replies at once with a state
//   such as {"state": "pending"} and is polled by another command, as the hair commands do.
// - Handlers run on the host's command thread (BasicRenderer: its main thread), one at a time.
// JSON stays text here so that this package needs no JSON library; a module parses it with its own.
namespace org::modules {

struct CommandRequest {
    std::string_view command;   // the name it was invoked by (a handler registered under several names reads it)
    std::string_view argsJson;  // the whole request object as JSON text, "command" and "request_id" included
};

struct CommandReply {
    bool ok = true;
    // ok: the reply's fields as JSON text (empty: none). Failed: the error message.
    std::string text;

    static CommandReply Ok(std::string json = {}) { return CommandReply{ true, std::move(json) }; }
    static CommandReply Error(std::string message) { return CommandReply{ false, std::move(message) }; }
};

// May also throw a std::exception, which fails the request with its what().
using CommandHandler = std::function<CommandReply(const CommandRequest&)>;

struct CommandDesc {
    std::string name;  // "hair.load"
    std::string help;  // one line for a command list; a host may drop it
};

class ICommandService {
public:
    static constexpr std::string_view kId = "org.modules.commands";
    static constexpr uint32_t kVersion = 1;

    virtual ~ICommandService() = default;

    // Registers a command, replacing one of the same name (as ControlCommandRegistry::Register). The command goes when
    // the registration does, unless another registration replaced it since.
    virtual Registration RegisterCommand(CommandDesc desc, CommandHandler handler) = 0;
};

} // namespace org::modules
