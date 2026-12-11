// core/ipc.cpp - see ipc.h.

#include "core/ipc.h"

#include <cctype>

namespace dayo::ipc {
namespace {

std::string_view trim_view(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return text;
}

std::string first_word_lower(std::string_view text, std::size_t* word_end) {
    std::string word;
    std::size_t i = 0;
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])) == 0) {
        word.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))));
        ++i;
    }
    if (word_end != nullptr) {
        *word_end = i;
    }
    return word;
}

}  // namespace

std::string socket_path(std::optional<std::string_view> env_value,
                        std::optional<std::string_view> runtime_dir, long uid) {
    if (env_value.has_value() && !env_value->empty()) {
        return std::string(*env_value);
    }
    if (runtime_dir.has_value() && !runtime_dir->empty()) {
        return std::string(*runtime_dir) + "/dayo.sock";
    }
    return "/tmp/dayo-" + std::to_string(uid) + ".sock";
}

bool parse_command(std::string_view line, const std::vector<std::string>& tags, Command& command,
                   std::string& error) {
    const std::string_view text = trim_view(line);
    if (text.empty()) {
        error = "empty command";
        return false;
    }
    std::size_t word_end = 0;
    const std::string word = first_word_lower(text, &word_end);
    const std::string_view rest = trim_view(text.substr(word_end));

    const auto no_args = [&](const char* name) {
        if (!rest.empty()) {
            error = std::string("command '") + name + "' takes no arguments";
            return false;
        }
        return true;
    };

    if (word == "ping") {
        if (!no_args("ping")) {
            return false;
        }
        command.kind = CommandKind::Ping;
        return true;
    }
    if (word == "query") {
        if (!no_args("query")) {
            return false;
        }
        command.kind = CommandKind::Query;
        return true;
    }
    if (word == "reload") {
        if (!no_args("reload")) {
            return false;
        }
        command.kind = CommandKind::Reload;
        command.action.kind = ActionKind::Reload;
        return true;
    }
    if (word == "quit") {
        if (!no_args("quit")) {
            return false;
        }
        command.kind = CommandKind::Quit;
        command.action.kind = ActionKind::Quit;
        return true;
    }
    if (word == "spawn") {
        if (rest.empty()) {
            error = "command 'spawn' requires a command";
            return false;
        }
        command.kind = CommandKind::Action;
        command.action = Action{};
        command.action.kind = ActionKind::Spawn;
        command.action.command = std::string(rest);
        return true;
    }
    if (word == "action") {
        if (rest.empty()) {
            error = "command 'action' requires an action";
            return false;
        }
        command.kind = CommandKind::Action;
        return parse_action_text(rest, tags, command.action, error);
    }
    // Bare action text, same syntax as a binding's right-hand side.
    command.kind = CommandKind::Action;
    return parse_action_text(text, tags, command.action, error);
}

}  // namespace dayo::ipc
