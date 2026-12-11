// core/ipc.h - dayo IPC protocol (compositor <-> dayoctl).
//
// Transport is a Unix stream socket at $DAYO_SOCKET or
// $XDG_RUNTIME_DIR/dayo.sock. The protocol is line based: the client sends
// one command line, the server answers with "OK ..." / "ERR <message>"
// lines terminated by a final "OK" or "ERR" line for queries.
//
// Commands:
//   PING                -> OK pong
//   QUERY               -> OK <dump lines> OK
//   RELOAD              -> OK reloaded | ERR ...
//   QUIT                -> OK bye (compositor exits)
//   SPAWN <command...>  -> OK spawned
//   <action text>       -> OK <action> | ERR ...   (same syntax as bindings)

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/config.h"

namespace dayo::ipc {

enum class CommandKind {
    Ping,
    Query,
    Reload,
    Quit,
    Action,
};

struct Command {
    CommandKind kind = CommandKind::Action;
    Action action{};  // valid when kind == Action
};

// Resolves the socket path: $DAYO_SOCKET, else $XDG_RUNTIME_DIR/dayo.sock,
// else /tmp/dayo-<uid>.sock. `env_value`/`runtime_dir` are injectable for tests.
std::string socket_path(std::optional<std::string_view> env_value,
                        std::optional<std::string_view> runtime_dir, long uid);

// Parse one command line. Returns false and fills `error` on failure.
bool parse_command(std::string_view line, const std::vector<std::string>& tags, Command& command,
                   std::string& error);

}  // namespace dayo::ipc
