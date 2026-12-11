// ctl/dayoctl.cpp - command-line client for the dayo IPC socket.
//
//   dayoctl [--socket PATH] <command...>
//
// Examples:
//   dayoctl ping
//   dayoctl query
//   dayoctl view 2
//   dayoctl focusstack next
//   dayoctl setlayout tile
//   dayoctl spawn foot
//   dayoctl reload
//   dayoctl quit
//
// Action syntax is identical to the right-hand side of a config binding.
// Exit status is 0 on success, 1 on transport/server errors, 2 on usage.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#include "core/ipc.h"

namespace {

void print_usage(std::FILE* out) {
    std::fprintf(out,
                 "Usage: dayoctl [--socket PATH] <command...>\n"
                 "Commands: ping | query | reload | quit | spawn <cmd...> | <action>\n"
                 "Actions:  spawn, close, togglefloating, togglefullscreen, zoom,\n"
                 "  focusstack next|prev, focusdir left|right|up|down,\n"
                 "  swap left|right|up|down, center, tag <tag>, toggletag <tag>,\n"
                 "  view <tag>|next|prev, toggleview <tag>,\n"
                 "  focusoutput next|prev|left|right|up|down,\n"
                 "  moveoutput next|prev|left|right|up|down,\n"
                 "  setlayout tile, cyclelayout next|prev,\n"
                 "  setmfact <n>, setnmaster <n>, togglegaps\n"
                 "Layout:   tile (dayo is tiling-only)\n");
}

std::string resolve_socket_path(const std::string& flag_value) {
    const char* env_socket = std::getenv("DAYO_SOCKET");
    const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    return dayo::ipc::socket_path(
        !flag_value.empty() ? std::optional<std::string_view>(flag_value)
                            : (env_socket != nullptr
                                   ? std::optional<std::string_view>(env_socket)
                                   : std::nullopt),
        runtime_dir != nullptr ? std::optional<std::string_view>(runtime_dir) : std::nullopt,
        static_cast<long>(::getuid()));
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string socket_flag;
    std::vector<std::string> words;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage(stdout);
            return 0;
        }
        if (arg == "--socket") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "dayoctl: --socket requires a path\n");
                return 2;
            }
            socket_flag = argv[++i];
        } else if (arg.rfind("--socket=", 0) == 0) {
            socket_flag = arg.substr(std::strlen("--socket="));
        } else if (arg.rfind("--", 0) == 0) {
            std::fprintf(stderr, "dayoctl: unknown option '%s'\n", arg.c_str());
            print_usage(stderr);
            return 2;
        } else {
            words.push_back(arg);
        }
    }
    if (words.empty()) {
        print_usage(stderr);
        return 2;
    }

    std::string line;
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (i != 0) {
            line.push_back(' ');
        }
        line += words[i];
    }

    const std::string path = resolve_socket_path(socket_flag);
    if (path.size() >= sizeof(sockaddr_un::sun_path)) {
        std::fprintf(stderr, "dayoctl: socket path too long: %s\n", path.c_str());
        return 1;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        std::perror("dayoctl: socket");
        return 1;
    }
    timeval timeout{};
    timeout.tv_sec = 5;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        std::fprintf(stderr, "dayoctl: cannot connect to %s (is dayo running?): %s\n",
                     path.c_str(), std::strerror(errno));
        ::close(fd);
        return 1;
    }
    const std::string request = line + "\n";
    if (::send(fd, request.data(), request.size(), MSG_NOSIGNAL) < 0) {
        std::perror("dayoctl: send");
        ::close(fd);
        return 1;
    }
    std::string response;
    char buffer[4096];
    while (true) {
        const ssize_t received = ::recv(fd, buffer, sizeof(buffer), 0);
        if (received > 0) {
            response.append(buffer, static_cast<std::size_t>(received));
        } else if (received == 0) {
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                std::fprintf(stderr, "dayoctl: timed out waiting for a response\n");
                ::close(fd);
                return 1;
            }
            std::perror("dayoctl: recv");
            ::close(fd);
            return 1;
        }
    }
    ::close(fd);

    if (response.empty()) {
        std::fprintf(stderr, "dayoctl: empty response from %s\n", path.c_str());
        return 1;
    }
    if (starts_with(response, "ERR")) {
        std::fputs(response.c_str(), stderr);
        if (response.back() != '\n') {
            std::fputc('\n', stderr);
        }
        return 1;
    }
    // Strip protocol framing: a lone "OK" first line and a trailing "OK".
    std::string payload = response;
    if (starts_with(payload, "OK ")) {
        payload = payload.substr(3);
    } else if (starts_with(payload, "OK\n")) {
        payload = payload.substr(3);
        if (payload.size() >= 3 && payload.compare(payload.size() - 3, 3, "OK\n") == 0) {
            payload.erase(payload.size() - 3);
        }
    } else if (payload == "OK\n") {
        payload.clear();
    }
    std::fputs(payload.c_str(), stdout);
    return 0;
}
