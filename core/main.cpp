// core/main.cpp - dayo entry point.
//
//   dayo [--config PATH] [--check] [--help] [--version]
//
// Config search order: --config, $DAYO_CONFIG, $XDG_CONFIG_HOME/dayo/dayo.conf,
// ~/.config/dayo/dayo.conf, ./dayo.conf. A missing file in run mode falls
// back to built-in defaults with a small built-in binding set; --check
// always requires an existing, valid file.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

#include "core/config.h"
#include "core/server.h"

namespace {

constexpr const char* kVersion = "0.1.0";

void print_usage(std::FILE* out) {
    std::fprintf(out,
                 "dayo %s - a tiling Wayland compositor\n"
                 "\n"
                 "Usage: dayo [options]\n"
                 "  --config PATH   use PATH as the config file\n"
                 "  --check         validate the config file and exit\n"
                 "  --version       print the version and exit\n"
                 "  --help          show this help\n"
                 "\n"
                 "Config search: --config, $DAYO_CONFIG, "
                 "$XDG_CONFIG_HOME/dayo/dayo.conf,\n"
                 "  ~/.config/dayo/dayo.conf, ./dayo.conf\n"
                 "Environment: DAYO_HEADLESS_OUTPUT=WxH runs on the headless backend\n"
                 "  (one output of the given size; intended for testing/CI).\n"
                 "Control a running dayo with dayoctl(1).\n",
                 kVersion);
}

std::string env_or(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
}

bool file_exists(const std::string& path) {
    return !path.empty() && ::access(path.c_str(), R_OK) == 0;
}

std::string default_config_path() {
    std::vector<std::string> candidates;
    const std::string from_env = env_or("DAYO_CONFIG");
    if (!from_env.empty()) {
        candidates.push_back(from_env);
    }
    const std::string xdg = env_or("XDG_CONFIG_HOME");
    if (!xdg.empty()) {
        candidates.push_back(xdg + "/dayo/dayo.conf");
    }
    const std::string home = env_or("HOME");
    if (!home.empty()) {
        candidates.push_back(home + "/.config/dayo/dayo.conf");
    }
    candidates.push_back("dayo.conf");
    for (const std::string& candidate : candidates) {
        if (file_exists(candidate)) {
            return candidate;
        }
    }
    // Nothing exists: point at the canonical XDG location for diagnostics.
    if (!xdg.empty()) {
        return xdg + "/dayo/dayo.conf";
    }
    if (!home.empty()) {
        return home + "/.config/dayo/dayo.conf";
    }
    return "dayo.conf";
}

// Small built-in binding set used only when no config file exists at all.
std::vector<dayo::Binding> builtin_bindings() {
    const dayo::ParseResult parsed = dayo::parse_config(
        "[bindings]\n"
        "Super+Return = spawn foot\n"
        "Super+q = close\n"
        "Super+v = togglefloating\n"
        "Super+f = togglefullscreen\n"
        "Super+Tab = focusstack next\n"
        "Super+Shift+Tab = focusstack prev\n"
        "Super+h = focusdir left\n"
        "Super+j = focusdir down\n"
        "Super+k = focusdir up\n"
        "Super+l = focusdir right\n"
        "Super+r = reload\n"
        "Super+Shift+q = quit\n",
        "<builtin>");
    return parsed.config.bindings;
}

}  // namespace

int main(int argc, char* argv[]) {
    bool check_only = false;
    std::string config_flag;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage(stdout);
            return 0;
        }
        if (arg == "--version" || arg == "-V") {
            std::printf("dayo %s\n", kVersion);
            return 0;
        }
        if (arg == "--check") {
            check_only = true;
        } else if (arg == "--config") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "dayo: --config requires a path\n");
                return 2;
            }
            config_flag = argv[++i];
        } else if (arg.rfind("--config=", 0) == 0) {
            config_flag = arg.substr(std::strlen("--config="));
            if (config_flag.empty()) {
                std::fprintf(stderr, "dayo: --config requires a path\n");
                return 2;
            }
        } else {
            std::fprintf(stderr, "dayo: unknown argument '%s'\n", arg.c_str());
            print_usage(stderr);
            return 2;
        }
    }

    enum wlr_log_importance log_level = WLR_INFO;
    if (const char* env_log = std::getenv("WLR_LOG")) {
        if (std::strcmp(env_log, "error") == 0) {
            log_level = WLR_ERROR;
        } else if (std::strcmp(env_log, "warn") == 0 || std::strcmp(env_log, "info") == 0) {
            log_level = WLR_INFO;
        } else if (std::strcmp(env_log, "debug") == 0) {
            log_level = WLR_DEBUG;
        }
    }
    wlr_log_init(log_level, nullptr);
    const std::string config_path = config_flag.empty() ? default_config_path() : config_flag;

    if (check_only) {
        const dayo::ParseResult result = dayo::load_config(config_path);
        if (!result.ok()) {
            std::fputs(result.error_report().c_str(), stderr);
            return 1;
        }
        std::printf("%s: OK\n", config_path.c_str());
        return 0;
    }

    dayo::Config config;
    if (file_exists(config_path)) {
        const dayo::ParseResult result = dayo::load_config(config_path);
        if (!result.ok()) {
            std::fprintf(stderr, "dayo: invalid config %s:\n%s", config_path.c_str(),
                         result.error_report().c_str());
            return 1;
        }
        config = result.config;
    } else {
        wlr_log(WLR_INFO, "no config file at %s; using built-in defaults", config_path.c_str());
        config = dayo::parse_config("").config;
        config.bindings = builtin_bindings();
    }

    dayo::Server server(std::move(config), config_path);
    return server.run();
}
