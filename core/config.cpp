// core/config.cpp - parser for dayo.conf.
//
// The implementation is deliberately dependency-free and written as a
// sequence of small, readable passes:
//
//   1. lex lines into directives (sections, keys, values)
//   2. collect and resolve variables
//   3. parse scalar settings
//   4. parse outputs, bindings, and window rules
//
// All diagnostics are collected instead of stopping at the first error, so a
// single run of `dayo --check` reports as many mistakes as possible.

#include "core/config.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace dayo {
namespace {

// ---------------------------------------------------------------------------
// String helpers
// ---------------------------------------------------------------------------

bool is_horizontal_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && is_horizontal_space(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && is_horizontal_space(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

std::string to_lower(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        result.push_back(static_cast<char>(std::tolower(byte)));
    }
    return result;
}

bool equals_ignore_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto left = static_cast<unsigned char>(a[i]);
        const auto right = static_cast<unsigned char>(b[i]);
        if (std::tolower(left) != std::tolower(right)) {
            return false;
        }
    }
    return true;
}

bool is_identifier_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool is_identifier_char(char c) {
    return is_identifier_start(c) || (c >= '0' && c <= '9');
}

bool is_identifier(std::string_view text) {
    if (text.empty() || !is_identifier_start(text.front())) {
        return false;
    }
    return std::all_of(text.begin() + 1, text.end(), is_identifier_char);
}

bool is_keysym_name(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_';
    });
}

std::vector<std::string_view> split_words(std::string_view text) {
    std::vector<std::string_view> words;
    std::size_t position = 0;
    while (position < text.size()) {
        while (position < text.size() && is_horizontal_space(text[position])) {
            ++position;
        }
        const std::size_t start = position;
        while (position < text.size() && !is_horizontal_space(text[position])) {
            ++position;
        }
        if (position > start) {
            words.push_back(text.substr(start, position - start));
        }
    }
    return words;
}

std::string join_quoted(const std::vector<std::string>& names) {
    std::ostringstream out;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i != 0) {
            out << ", ";
        }
        out << '\'' << names[i] << '\'';
    }
    return out.str();
}

// ---------------------------------------------------------------------------
// Value parsing
// ---------------------------------------------------------------------------

std::optional<bool> parse_bool(std::string_view text) {
    text = trim(text);
    if (equals_ignore_case(text, "true") || equals_ignore_case(text, "yes") ||
        equals_ignore_case(text, "on") || text == "1") {
        return true;
    }
    if (equals_ignore_case(text, "false") || equals_ignore_case(text, "no") ||
        equals_ignore_case(text, "off") || text == "0") {
        return false;
    }
    return std::nullopt;
}

std::optional<long long> parse_integer(std::string_view text) {
    text = trim(text);
    if (text.empty()) {
        return std::nullopt;
    }
    if (text.front() == '+') {
        text.remove_prefix(1);
        if (text.empty()) {
            return std::nullopt;
        }
    }
    long long value = 0;
    const auto* begin = text.data();
    const auto* end = text.data() + text.size();
    const auto [pointer, error] = std::from_chars(begin, end, value);
    if (error != std::errc() || pointer != end) {
        return std::nullopt;
    }
    return value;
}

std::optional<int> parse_int(std::string_view text) {
    const auto value = parse_integer(text);
    if (!value.has_value() || *value < std::numeric_limits<int>::min() ||
        *value > std::numeric_limits<int>::max()) {
        return std::nullopt;
    }
    return static_cast<int>(*value);
}

std::optional<double> parse_number(std::string_view text) {
    text = trim(text);
    if (text.empty()) {
        return std::nullopt;
    }
    if (text.front() == '+') {
        text.remove_prefix(1);
        if (text.empty()) {
            return std::nullopt;
        }
    }
    double value = 0.0;
    const auto* begin = text.data();
    const auto* end = text.data() + text.size();
    const auto [pointer, error] = std::from_chars(begin, end, value);
    if (error != std::errc() || pointer != end || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

std::optional<Color> parse_color(std::string_view text) {
    text = trim(text);
    if (text.size() != 7 && text.size() != 9) {
        return std::nullopt;
    }
    if (text.front() != '#') {
        return std::nullopt;
    }
    std::uint8_t bytes[4] = {0, 0, 0, 255};
    const std::size_t channels = (text.size() - 1) / 2;
    for (std::size_t i = 0; i < channels; ++i) {
        const int high = hex_digit(text[1 + i * 2]);
        const int low = hex_digit(text[2 + i * 2]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        bytes[i] = static_cast<std::uint8_t>(high * 16 + low);
    }
    return Color{bytes[0], bytes[1], bytes[2], bytes[3]};
}

std::optional<Layout> layout_from_string(std::string_view text) {
    const std::string value = to_lower(trim(text));
    if (value == "tile") {
        return Layout::Tile;
    }
    return std::nullopt;
}

std::optional<OutputTransform> parse_transform(std::string_view text) {
    const std::string value = to_lower(trim(text));
    if (value == "normal") {
        return OutputTransform::Normal;
    }
    if (value == "90") {
        return OutputTransform::Rotate90;
    }
    if (value == "180") {
        return OutputTransform::Rotate180;
    }
    if (value == "270") {
        return OutputTransform::Rotate270;
    }
    if (value == "flipped") {
        return OutputTransform::Flipped;
    }
    if (value == "flipped-90") {
        return OutputTransform::Flipped90;
    }
    if (value == "flipped-180") {
        return OutputTransform::Flipped180;
    }
    if (value == "flipped-270") {
        return OutputTransform::Flipped270;
    }
    return std::nullopt;
}

std::optional<AccelProfile> parse_accel_profile(std::string_view text) {
    const std::string value = to_lower(trim(text));
    if (value == "adaptive") {
        return AccelProfile::Adaptive;
    }
    if (value == "flat") {
        return AccelProfile::Flat;
    }
    return std::nullopt;
}

std::optional<ClickMethod> parse_click_method(std::string_view text) {
    const std::string value = to_lower(trim(text));
    if (value == "button_areas") {
        return ClickMethod::ButtonAreas;
    }
    if (value == "clickfinger") {
        return ClickMethod::ClickFinger;
    }
    if (value == "none") {
        return ClickMethod::None;
    }
    return std::nullopt;
}

std::optional<ScrollMethod> parse_scroll_method(std::string_view text) {
    const std::string value = to_lower(trim(text));
    if (value == "two_finger") {
        return ScrollMethod::TwoFinger;
    }
    if (value == "edge") {
        return ScrollMethod::Edge;
    }
    if (value == "button") {
        return ScrollMethod::Button;
    }
    if (value == "none") {
        return ScrollMethod::None;
    }
    return std::nullopt;
}

std::optional<Direction> parse_direction(std::string_view text) {
    const std::string value = to_lower(trim(text));
    if (value == "left") {
        return Direction::Left;
    }
    if (value == "right") {
        return Direction::Right;
    }
    if (value == "up") {
        return Direction::Up;
    }
    if (value == "down") {
        return Direction::Down;
    }
    return std::nullopt;
}

std::optional<Step> parse_step(std::string_view text) {
    const std::string value = to_lower(trim(text));
    if (value == "next") {
        return Step::Next;
    }
    if (value == "prev") {
        return Step::Prev;
    }
    return std::nullopt;
}

std::optional<Size> parse_size(std::string_view text) {
    text = trim(text);
    const auto separator = text.find_first_of("xX");
    if (separator == std::string_view::npos) {
        return std::nullopt;
    }
    const auto width = parse_int(text.substr(0, separator));
    const auto height = parse_int(text.substr(separator + 1));
    if (!width.has_value() || !height.has_value() || *width <= 0 || *height <= 0) {
        return std::nullopt;
    }
    return Size{*width, *height};
}

// Parses "X,Y". Keywords such as "auto" and "center" are handled by callers.
std::optional<Position> parse_absolute_position(std::string_view text) {
    text = trim(text);
    const auto comma = text.find(',');
    if (comma == std::string_view::npos) {
        return std::nullopt;
    }
    const auto x = parse_int(text.substr(0, comma));
    const auto y = parse_int(text.substr(comma + 1));
    if (!x.has_value() || !y.has_value()) {
        return std::nullopt;
    }
    return Position{Position::Kind::Absolute, *x, *y};
}

std::optional<OutputMode> parse_output_mode(std::string_view text) {
    text = trim(text);
    std::string_view size_text = text;
    std::optional<double> refresh_hz;

    const auto at = text.find('@');
    if (at != std::string_view::npos) {
        size_text = text.substr(0, at);
        refresh_hz = parse_number(text.substr(at + 1));
        if (!refresh_hz.has_value() || *refresh_hz <= 0.0 || *refresh_hz > 1000.0) {
            return std::nullopt;
        }
    }

    const auto separator = size_text.find_first_of("xX");
    if (separator == std::string_view::npos) {
        return std::nullopt;
    }
    const auto width = parse_int(size_text.substr(0, separator));
    const auto height = parse_int(size_text.substr(separator + 1));
    if (!width.has_value() || !height.has_value() || *width <= 0 || *height <= 0 ||
        *width > 65535 || *height > 65535) {
        return std::nullopt;
    }

    OutputMode mode;
    mode.width = *width;
    mode.height = *height;
    if (refresh_hz.has_value()) {
        mode.refresh_mhz = static_cast<int>(std::llround(*refresh_hz * 1000.0));
    }
    return mode;
}

// ---------------------------------------------------------------------------
// Section header parsing
// ---------------------------------------------------------------------------

enum class Section {
    None,
    Variables,
    Core,
    Appearance,
    Layout,
    Input,
    Output,
    Startup,
    Bindings,
    Rule,
};

struct Directive {
    Section section = Section::None;
    std::string section_arg;
    int block = -1;  // only meaningful for [rule] blocks
    std::string key;
    std::string value;
    int line = 0;
};

struct RuleHeader {
    int block = 0;
    int line = 0;
    std::string label;
};

struct LexResult {
    std::vector<Directive> directives;
    std::vector<RuleHeader> rule_headers;
    std::vector<Diagnostic> errors;
};

class Lexer {
public:
    explicit Lexer(std::string_view text) : text_(text) {}

    LexResult run() {
        if (text_.starts_with("\xEF\xBB\xBF")) {
            text_.remove_prefix(3);
        }

        std::size_t position = 0;
        int line_number = 1;
        while (position <= text_.size()) {
            const auto newline = text_.find('\n', position);
            std::string_view line = text_.substr(
                position, newline == std::string_view::npos ? std::string_view::npos
                                                            : newline - position);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }

            handle_line(line, line_number);

            if (newline == std::string_view::npos) {
                break;
            }
            position = newline + 1;
            ++line_number;
        }
        return std::move(result_);
    }

private:
    void fail(int line, std::string message) {
        result_.errors.push_back(Diagnostic{line, std::move(message)});
    }

    void handle_line(std::string_view line, int line_number) {
        line = trim(line);
        if (line.empty() || line.front() == '#') {
            return;
        }

        if (line.front() == '[') {
            handle_header(line, line_number);
            return;
        }

        if (section_ == Section::None) {
            fail(line_number, "directive outside of a section");
            return;
        }

        const auto equals = line.find('=');
        if (equals == std::string_view::npos) {
            fail(line_number, "expected 'key = value'");
            return;
        }

        std::string key(trim(line.substr(0, equals)));
        if (key.empty()) {
            fail(line_number, "empty key");
            return;
        }

        result_.directives.push_back(Directive{
            section_,
            section_arg_,
            block_,
            std::move(key),
            std::string(trim(line.substr(equals + 1))),
            line_number,
        });
    }

    void handle_header(std::string_view line, int line_number) {
        const auto close = line.find(']');
        if (close == std::string_view::npos) {
            fail(line_number, "unterminated section header");
            section_ = Section::None;
            return;
        }
        if (!trim(line.substr(close + 1)).empty()) {
            fail(line_number, "unexpected text after section header");
            section_ = Section::None;
            return;
        }

        const std::string_view inner = trim(line.substr(1, close - 1));
        if (inner.empty()) {
            fail(line_number, "empty section header");
            section_ = Section::None;
            return;
        }

        const auto name_end = inner.find_first_of(" \t");
        const std::string name =
            to_lower(inner.substr(0, name_end == std::string_view::npos ? inner.size() : name_end));
        const std::string argument =
            name_end == std::string_view::npos
                ? std::string()
                : std::string(trim(inner.substr(name_end + 1)));

        Section section = Section::None;
        bool takes_argument = false;
        bool requires_argument = false;

        if (name == "vars") {
            section = Section::Variables;
        } else if (name == "core") {
            section = Section::Core;
        } else if (name == "appearance") {
            section = Section::Appearance;
        } else if (name == "layout") {
            section = Section::Layout;
        } else if (name == "input") {
            section = Section::Input;
        } else if (name == "output") {
            section = Section::Output;
            takes_argument = true;
            requires_argument = true;
        } else if (name == "startup") {
            section = Section::Startup;
        } else if (name == "bindings") {
            section = Section::Bindings;
        } else if (name == "rule") {
            section = Section::Rule;
            takes_argument = true;
        } else {
            fail(line_number, "unknown section '[" + name + "]'");
            section_ = Section::None;
            return;
        }

        if (requires_argument && argument.empty()) {
            fail(line_number, "section '[" + name + "]' requires a name");
            section_ = Section::None;
            return;
        }
        if (!takes_argument && !argument.empty()) {
            fail(line_number, "section '[" + name + "]' does not take an argument");
            section_ = Section::None;
            return;
        }

        section_ = section;
        section_arg_ = argument;

        if (section == Section::Rule) {
            block_ = static_cast<int>(result_.rule_headers.size());
            result_.rule_headers.push_back(RuleHeader{block_, line_number, argument});
        }
    }

    std::string_view text_;
    Section section_ = Section::None;
    std::string section_arg_;
    int block_ = -1;
    LexResult result_;
};

// ---------------------------------------------------------------------------
// Variables
// ---------------------------------------------------------------------------

class VariableResolver {
public:
    struct Definition {
        std::string value;
        int line = 0;
    };

    void define(std::string name, std::string raw_value, int line) {
        definitions_[std::move(name)] = Definition{std::move(raw_value), line};
    }

    bool defined(std::string_view name) const {
        return definitions_.contains(std::string(name));
    }

    void resolve_all(std::vector<Diagnostic>& errors) {
        for (const auto& [name, definition] : definitions_) {
            (void)definition;
            resolve(name, errors);
        }
    }

    // Expand $name references in a directive value. Failed or undefined
    // variables are left verbatim; failed definitions already have their own
    // diagnostic.
    std::string expand(std::string_view text) const {
        std::string result;
        result.reserve(text.size());
        for (std::size_t i = 0; i < text.size();) {
            if (text[i] != '$') {
                result.push_back(text[i++]);
                continue;
            }
            if (i + 1 < text.size() && text[i + 1] == '$') {
                result.push_back('$');
                i += 2;
                continue;
            }
            if (i + 1 < text.size() && is_identifier_start(text[i + 1])) {
                std::size_t end = i + 2;
                while (end < text.size() && is_identifier_char(text[end])) {
                    ++end;
                }
                const std::string name(text.substr(i + 1, end - i - 1));
                const auto found = resolved_.find(name);
                if (found != resolved_.end()) {
                    result += found->second;
                } else {
                    result += text.substr(i, end - i);
                }
                i = end;
                continue;
            }
            result.push_back(text[i++]);
        }
        return result;
    }

    const std::map<std::string, std::string>& resolved() const { return resolved_; }

private:
    enum class State {
        Unvisited,
        Visiting,
        Done,
        Failed,
    };

    State state_of(const std::string& name) const {
        const auto found = states_.find(name);
        return found == states_.end() ? State::Unvisited : found->second;
    }

    void report_cycle(const std::string& name, std::vector<Diagnostic>& errors) {
        const auto begin = std::find(stack_.begin(), stack_.end(), name);
        std::ostringstream chain;
        chain << "variable cycle: ";
        if (begin != stack_.end()) {
            for (auto it = begin; it != stack_.end(); ++it) {
                chain << '$' << *it << " -> ";
            }
        }
        chain << '$' << name;
        const auto line = definitions_.at(name).line;
        errors.push_back(Diagnostic{line, chain.str()});
    }

    bool resolve(const std::string& name, std::vector<Diagnostic>& errors) {
        const State state = state_of(name);
        if (state == State::Done) {
            return true;
        }
        if (state == State::Failed) {
            return false;
        }
        if (state == State::Visiting) {
            report_cycle(name, errors);
            states_[name] = State::Failed;
            return false;
        }

        states_[name] = State::Visiting;
        stack_.push_back(name);

        std::string result;
        const bool ok = expand_definition(definitions_.at(name).value, result, errors);

        stack_.pop_back();
        if (!ok) {
            states_[name] = State::Failed;
            return false;
        }

        resolved_[name] = std::move(result);
        states_[name] = State::Done;
        return true;
    }

    bool expand_definition(std::string_view text, std::string& result,
                           std::vector<Diagnostic>& errors) {
        result.reserve(text.size());
        for (std::size_t i = 0; i < text.size();) {
            if (text[i] != '$') {
                result.push_back(text[i++]);
                continue;
            }
            if (i + 1 < text.size() && text[i + 1] == '$') {
                result.push_back('$');
                i += 2;
                continue;
            }
            if (i + 1 < text.size() && is_identifier_start(text[i + 1])) {
                std::size_t end = i + 2;
                while (end < text.size() && is_identifier_char(text[end])) {
                    ++end;
                }
                const std::string name(text.substr(i + 1, end - i - 1));
                if (!definitions_.contains(name)) {
                    result += text.substr(i, end - i);
                    i = end;
                    continue;
                }
                if (state_of(name) == State::Visiting) {
                    report_cycle(name, errors);
                    states_[name] = State::Failed;
                    return false;
                }
                if (!resolve(name, errors)) {
                    return false;
                }
                result += resolved_.at(name);
                i = end;
                continue;
            }
            result.push_back(text[i++]);
        }
        return true;
    }

    std::map<std::string, Definition> definitions_;
    std::map<std::string, std::string> resolved_;
    std::map<std::string, State> states_;
    std::vector<std::string> stack_;
};

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

class Parser {
public:
    Parser(std::string_view text, std::string filename)
        : filename_(std::move(filename)), lexed_(Lexer(text).run()) {}

    ParseResult run();

private:
    // Passes.
    void parse_variables();
    void parse_settings();
    void parse_outputs();
    void parse_bindings();
    void parse_rules();

    // Settings.
    void parse_core(const Directive& directive);
    void parse_appearance(const Directive& directive);
    void parse_layout(const Directive& directive);
    void parse_input(const Directive& directive);
    void parse_startup(const Directive& directive);
    void parse_output(const Directive& directive);

    // Bindings.
    bool parse_action(std::string_view text, Action& action, std::string& error) const;
    bool parse_tag_ref(std::string_view text, bool allow_next_prev, TagRef& tag,
                       std::string& error) const;
    std::optional<std::uint32_t> tag_mask(std::string_view text, std::string& error) const;

    // Rules.
    void parse_rule_field(WindowRule& rule, const Directive& directive);

    // Shared helpers.
    std::string value(const Directive& directive) const {
        return variables_.expand(directive.value);
    }
    bool claim_key(const std::string& scope, const std::string& key, int line);
    void fail(int line, std::string message) {
        result_.errors.push_back(Diagnostic{line, std::move(message)});
    }
    void unknown_key(const Directive& directive, std::string_view section);
    bool set_bool(const Directive& directive, std::string_view text, bool& field);
    bool set_int(const Directive& directive, std::string_view text, int& field, int minimum);
    bool set_number(const Directive& directive, std::string_view text, double& field,
                    double minimum, double maximum);
    bool set_color(const Directive& directive, std::string_view text, Color& field);

    std::string filename_;
    LexResult lexed_;
    ParseResult result_;
    VariableResolver variables_;
    std::map<std::string, std::set<std::string>> seen_keys_;
};

// Free-function forms of tag/action parsing, shared with parse_action_text().
bool parse_tag_ref_with_tags(std::string_view text, bool allow_next_prev,
                             const std::vector<std::string>& tags, TagRef& tag,
                             std::string& error);
bool parse_action_with_tags(std::string_view text, const std::vector<std::string>& tags,
                            Action& action, std::string& error);

// Chord helpers are defined after the Parser class but used by parse_bindings.
std::optional<std::uint32_t> modifier_bits(std::string_view text);
struct MouseChordName {
    ChordType type = ChordType::MouseButton;
    MouseButton button = MouseButton::Left;
    WheelDirection wheel = WheelDirection::Up;
};
std::optional<MouseChordName> parse_mouse_name(std::string_view text);
std::string chord_id(const KeyChord& chord);
bool parse_chord(std::string_view text, KeyChord& chord, std::string& error);

ParseResult Parser::run() {
    result_.filename = filename_;
    for (Diagnostic& error : lexed_.errors) {
        result_.errors.push_back(std::move(error));
    }

    // $mod is always available unless the user overrides it in [vars].
    variables_.define("mod", "Super", 0);
    parse_variables();
    variables_.resolve_all(result_.errors);
    result_.config.variables = variables_.resolved();

    // Settings come first: bindings and rules need the configured tag names.
    parse_settings();
    parse_outputs();
    parse_bindings();
    parse_rules();
    return std::move(result_);
}

void Parser::parse_variables() {
    std::set<std::string> user_names;
    for (const Directive& directive : lexed_.directives) {
        if (directive.section != Section::Variables) {
            continue;
        }
        if (!is_identifier(directive.key)) {
            fail(directive.line,
                 "invalid variable name '" + directive.key +
                     "' (use letters, digits, and underscores)");
            continue;
        }
        if (!user_names.insert(directive.key).second) {
            fail(directive.line, "duplicate variable '" + directive.key + "'");
            continue;
        }
        variables_.define(directive.key, directive.value, directive.line);
    }
}

void Parser::parse_settings() {
    for (const Directive& directive : lexed_.directives) {
        switch (directive.section) {
            case Section::Core:
                parse_core(directive);
                break;
            case Section::Appearance:
                parse_appearance(directive);
                break;
            case Section::Layout:
                parse_layout(directive);
                break;
            case Section::Input:
                parse_input(directive);
                break;
            case Section::Startup:
                parse_startup(directive);
                break;
            default:
                break;
        }
    }
}

void Parser::parse_outputs() {
    for (const Directive& directive : lexed_.directives) {
        if (directive.section == Section::Output) {
            parse_output(directive);
        }
    }
}

void Parser::parse_bindings() {
    std::map<std::string, std::string> seen_chords;

    for (const Directive& directive : lexed_.directives) {
        if (directive.section != Section::Bindings) {
            continue;
        }

        Binding binding;
        binding.line = directive.line;

        std::string error;
        // Keys expand variables too ($mod+Return), like values do.
        const std::string expanded_key = variables_.expand(directive.key);
        if (!parse_chord(expanded_key, binding.chord, error)) {
            fail(directive.line, error + " (binding '" + directive.key + "')");
            continue;
        }

        const std::string id = chord_id(binding.chord);
        if (seen_chords.contains(id)) {
            fail(directive.line, "duplicate binding for '" + directive.key + "'");
            continue;
        }

        if (!parse_action(value(directive), binding.action, error)) {
            fail(directive.line, error + " (binding '" + directive.key + "')");
            continue;
        }

        seen_chords.emplace(id, directive.key);
        result_.config.bindings.push_back(std::move(binding));
    }
}

void Parser::parse_rules() {
    std::map<int, std::vector<const Directive*>> directives_by_block;
    for (const Directive& directive : lexed_.directives) {
        if (directive.section == Section::Rule) {
            directives_by_block[directive.block].push_back(&directive);
        }
    }

    for (const RuleHeader& header : lexed_.rule_headers) {
        const auto found = directives_by_block.find(header.block);
        if (found == directives_by_block.end() || found->second.empty()) {
            continue;
        }

        WindowRule rule;
        rule.line = header.line;
        rule.label = header.label;

        std::set<std::string> keys;
        for (const Directive* directive : found->second) {
            const std::string key = to_lower(directive->key);
            if (!keys.insert(key).second) {
                fail(directive->line, "duplicate key '" + directive->key + "'");
                continue;
            }
            parse_rule_field(rule, *directive);
        }
        result_.config.rules.push_back(std::move(rule));
    }
}

// ---------------------------------------------------------------------------
// Settings sections
// ---------------------------------------------------------------------------

void Parser::parse_core(const Directive& directive) {
    const std::string key = to_lower(directive.key);
    if (!claim_key("core", key, directive.line)) {
        return;
    }
    const std::string text = value(directive);

    if (key == "tags") {
        const auto words = split_words(text);
        if (words.empty()) {
            fail(directive.line, "'tags' requires at least one name");
            return;
        }
        if (words.size() > 32) {
            fail(directive.line, "'tags' supports at most 32 entries");
            return;
        }

        std::vector<std::string> tags;
        std::set<std::string> seen;
        tags.reserve(words.size());
        for (const std::string_view word : words) {
            std::string name(word);
            if (!seen.insert(name).second) {
                fail(directive.line, "duplicate tag name '" + name + "'");
                return;
            }
            tags.push_back(std::move(name));
        }
        result_.config.core.tags = std::move(tags);
    } else if (key == "xwayland") {
        set_bool(directive, text, result_.config.core.xwayland);
    } else if (key == "cursor_theme") {
        result_.config.core.cursor_theme = text;
    } else if (key == "cursor_size") {
        set_int(directive, text, result_.config.core.cursor_size, 1);
    } else if (key == "focus_follows_mouse") {
        set_bool(directive, text, result_.config.core.focus_follows_mouse);
    } else if (key == "focus_on_click") {
        set_bool(directive, text, result_.config.core.focus_on_click);
    } else if (key == "focus_on_activate") {
        set_bool(directive, text, result_.config.core.focus_on_activate);
    } else if (key == "raise_on_focus") {
        set_bool(directive, text, result_.config.core.raise_on_focus);
    } else if (key == "new_is_master") {
        set_bool(directive, text, result_.config.core.new_is_master);
    } else if (key == "warp_cursor") {
        set_bool(directive, text, result_.config.core.warp_cursor);
    } else {
        unknown_key(directive, "core");
    }
}

void Parser::parse_appearance(const Directive& directive) {
    const std::string key = to_lower(directive.key);
    if (!claim_key("appearance", key, directive.line)) {
        return;
    }
    const std::string text = value(directive);

    if (key == "border_width") {
        set_int(directive, text, result_.config.appearance.border_width, 0);
    } else if (key == "smart_borders") {
        set_bool(directive, text, result_.config.appearance.smart_borders);
    } else if (key == "color_focus") {
        set_color(directive, text, result_.config.appearance.color_focus);
    } else if (key == "color_unfocus") {
        set_color(directive, text, result_.config.appearance.color_unfocus);
    } else if (key == "color_urgent") {
        set_color(directive, text, result_.config.appearance.color_urgent);
    } else if (key == "background") {
        set_color(directive, text, result_.config.appearance.background);
    } else {
        unknown_key(directive, "appearance");
    }
}

void Parser::parse_layout(const Directive& directive) {
    const std::string key = to_lower(directive.key);
    if (!claim_key("layout", key, directive.line)) {
        return;
    }
    const std::string text = value(directive);

    if (key == "default") {
        const auto layout = layout_from_string(text);
        if (!layout.has_value()) {
            fail(directive.line,
                 "invalid layout '" + text +
                     "' (expected tile)");
            return;
        }
        result_.config.layout.default_layout = *layout;
    } else if (key == "mfact") {
        const auto number = parse_number(text);
        if (!number.has_value()) {
            fail(directive.line, "expected a number for 'mfact', got '" + text + "'");
            return;
        }
        if (*number <= 0.0 || *number >= 1.0) {
            fail(directive.line, "'mfact' must be between 0 and 1 (exclusive)");
            return;
        }
        result_.config.layout.mfact = *number;
    } else if (key == "nmaster") {
        set_int(directive, text, result_.config.layout.nmaster, 0);
    } else if (key == "gaps_inner") {
        set_int(directive, text, result_.config.layout.gaps_inner, 0);
    } else if (key == "gaps_outer") {
        set_int(directive, text, result_.config.layout.gaps_outer, 0);
    } else if (key == "smart_gaps") {
        set_bool(directive, text, result_.config.layout.smart_gaps);
    } else {
        unknown_key(directive, "layout");
    }
}

void Parser::parse_input(const Directive& directive) {
    const std::string key = to_lower(directive.key);
    if (!claim_key("input", key, directive.line)) {
        return;
    }
    const std::string text = value(directive);

    if (key == "keyboard_layout") {
        if (text.empty()) {
            fail(directive.line, "'keyboard_layout' must not be empty");
            return;
        }
        result_.config.input.keyboard_layout = text;
    } else if (key == "keyboard_variant") {
        result_.config.input.keyboard_variant = text;
    } else if (key == "keyboard_model") {
        result_.config.input.keyboard_model = text;
    } else if (key == "keyboard_options") {
        result_.config.input.keyboard_options = text;
    } else if (key == "repeat_rate") {
        set_int(directive, text, result_.config.input.repeat_rate, 0);
    } else if (key == "repeat_delay") {
        set_int(directive, text, result_.config.input.repeat_delay, 0);
    } else if (key == "pointer_accel") {
        set_number(directive, text, result_.config.input.pointer_accel, -1.0, 1.0);
    } else if (key == "accel_profile") {
        const auto profile = parse_accel_profile(text);
        if (!profile.has_value()) {
            fail(directive.line,
                 "invalid accel_profile '" + text + "' (expected adaptive or flat)");
            return;
        }
        result_.config.input.accel_profile = *profile;
    } else if (key == "natural_scroll") {
        set_bool(directive, text, result_.config.input.natural_scroll);
    } else if (key == "tap_to_click") {
        set_bool(directive, text, result_.config.input.tap_to_click);
    } else if (key == "tap_and_drag") {
        set_bool(directive, text, result_.config.input.tap_and_drag);
    } else if (key == "drag_lock") {
        set_bool(directive, text, result_.config.input.drag_lock);
    } else if (key == "left_handed") {
        set_bool(directive, text, result_.config.input.left_handed);
    } else if (key == "middle_emulation") {
        set_bool(directive, text, result_.config.input.middle_emulation);
    } else if (key == "disable_while_typing") {
        set_bool(directive, text, result_.config.input.disable_while_typing);
    } else if (key == "click_method") {
        const auto method = parse_click_method(text);
        if (!method.has_value()) {
            fail(directive.line,
                 "invalid click_method '" + text +
                     "' (expected button_areas, clickfinger, or none)");
            return;
        }
        result_.config.input.click_method = *method;
    } else if (key == "scroll_method") {
        const auto method = parse_scroll_method(text);
        if (!method.has_value()) {
            fail(directive.line,
                 "invalid scroll_method '" + text +
                     "' (expected two_finger, edge, button, or none)");
            return;
        }
        result_.config.input.scroll_method = *method;
    } else if (key == "scroll_factor") {
        const auto number = parse_number(text);
        if (!number.has_value() || *number <= 0.0) {
            fail(directive.line, "'scroll_factor' must be a positive number");
            return;
        }
        result_.config.input.scroll_factor = *number;
    } else {
        unknown_key(directive, "input");
    }
}

void Parser::parse_startup(const Directive& directive) {
    const std::string key = to_lower(directive.key);
    if (key == "exec_once") {
        const std::string text = value(directive);
        if (text.empty()) {
            fail(directive.line, "'exec_once' requires a command");
            return;
        }
        result_.config.exec_once.push_back(text);
        return;
    }
    unknown_key(directive, "startup");
}

void Parser::parse_output(const Directive& directive) {
    const std::string scope = "output:" + directive.section_arg;
    const std::string key = to_lower(directive.key);
    if (!claim_key(scope, key, directive.line)) {
        return;
    }

    OutputConfig& output = result_.config.outputs[directive.section_arg];
    const std::string text = value(directive);

    if (key == "enabled") {
        bool enabled = true;
        if (set_bool(directive, text, enabled)) {
            output.enabled = enabled;
        }
    } else if (key == "mode") {
        if (equals_ignore_case(text, "preferred")) {
            output.mode = OutputMode{};
            return;
        }
        const auto mode = parse_output_mode(text);
        if (!mode.has_value()) {
            fail(directive.line,
                 "invalid mode '" + text + "' (expected preferred, WxH, or WxH@Hz)");
            return;
        }
        output.mode = *mode;
    } else if (key == "position") {
        if (equals_ignore_case(text, "auto")) {
            output.position = Position{};
            return;
        }
        const auto position = parse_absolute_position(text);
        if (!position.has_value()) {
            fail(directive.line, "invalid position '" + text + "' (expected auto or X,Y)");
            return;
        }
        output.position = *position;
    } else if (key == "scale") {
        const auto scale = parse_number(text);
        if (!scale.has_value() || *scale <= 0.0) {
            fail(directive.line, "'scale' must be a positive number");
            return;
        }
        output.scale = *scale;
    } else if (key == "transform") {
        const auto transform = parse_transform(text);
        if (!transform.has_value()) {
            fail(directive.line, "invalid transform '" + text + "'");
            return;
        }
        output.transform = *transform;
    } else if (key == "adaptive_sync") {
        bool adaptive_sync = false;
        if (set_bool(directive, text, adaptive_sync)) {
            output.adaptive_sync = adaptive_sync;
        }
    } else {
        unknown_key(directive, "output " + directive.section_arg);
    }
}

// ---------------------------------------------------------------------------
// Bindings
// ---------------------------------------------------------------------------

bool Parser::parse_action(std::string_view text, Action& action, std::string& error) const {
    return parse_action_with_tags(text, result_.config.core.tags, action, error);
}

bool parse_action_with_tags(std::string_view text, const std::vector<std::string>& tags,
                            Action& action, std::string& error) {
    text = trim(text);
    if (text.empty()) {
        error = "empty action";
        return false;
    }

    const auto separator = text.find_first_of(" \t");
    const std::string name = to_lower(text.substr(0, separator));
    const std::string_view args =
        separator == std::string_view::npos ? std::string_view()
                                            : trim(text.substr(separator + 1));

    const auto no_arguments = [&]() {
        if (args.empty()) {
            return true;
        }
        error = "action '" + name + "' takes no arguments";
        return false;
    };

    if (name == "spawn") {
        if (args.empty()) {
            error = "action 'spawn' requires a command";
            return false;
        }
        action.kind = ActionKind::Spawn;
        action.command = std::string(args);
        return true;
    }

    if (name == "close") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::Close;
        return true;
    }
    if (name == "togglefloating") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::ToggleFloating;
        return true;
    }
    if (name == "togglefullscreen") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::ToggleFullscreen;
        return true;
    }
    if (name == "zoom") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::Zoom;
        return true;
    }
    if (name == "center") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::Center;
        return true;
    }
    if (name == "movemouse") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::MoveMouse;
        return true;
    }
    if (name == "resizemouse") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::ResizeMouse;
        return true;
    }
    if (name == "togglegaps") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::ToggleGaps;
        return true;
    }
    if (name == "reload") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::Reload;
        return true;
    }
    if (name == "quit") {
        if (!no_arguments()) {
            return false;
        }
        action.kind = ActionKind::Quit;
        return true;
    }

    if (name == "focusdir" || name == "swap") {
        const auto direction = parse_direction(args);
        if (!direction.has_value()) {
            error = "action '" + name + "' expects left|right|up|down";
            return false;
        }
        action.kind = name == "focusdir" ? ActionKind::FocusDirection : ActionKind::Swap;
        action.direction = *direction;
        return true;
    }

    if (name == "focusstack") {
        const auto step = parse_step(args);
        if (!step.has_value()) {
            error = "action 'focusstack' expects next|prev";
            return false;
        }
        action.kind = ActionKind::FocusStack;
        action.step = *step;
        return true;
    }

    if (name == "tag" || name == "toggletag" || name == "toggleview") {
        TagRef tag;
        if (!parse_tag_ref_with_tags(args, false, tags, tag, error)) {
            return false;
        }
        action.kind = name == "tag"      ? ActionKind::Tag
                      : name == "toggletag" ? ActionKind::ToggleTag
                                            : ActionKind::ToggleView;
        action.tag = tag;
        return true;
    }

    if (name == "view") {
        TagRef tag;
        if (const auto step = parse_step(args)) {
            tag.kind = *step == Step::Next ? TagRef::Kind::Next : TagRef::Kind::Prev;
        } else if (!parse_tag_ref_with_tags(args, false, tags, tag, error)) {
            return false;
        }
        action.kind = ActionKind::View;
        action.tag = tag;
        return true;
    }

    if (name == "focusoutput" || name == "moveoutput") {
        if (const auto step = parse_step(args)) {
            action.step = *step;
            action.use_direction = false;
        } else if (const auto direction = parse_direction(args)) {
            action.direction = *direction;
            action.use_direction = true;
        } else {
            error = "action '" + name + "' expects next|prev|left|right|up|down";
            return false;
        }
        action.kind =
            name == "focusoutput" ? ActionKind::FocusOutput : ActionKind::MoveOutput;
        return true;
    }

    if (name == "setlayout") {
        const auto layout = layout_from_string(args);
        if (!layout.has_value()) {
            error = "action 'setlayout' expects tile";
            return false;
        }
        action.kind = ActionKind::SetLayout;
        action.layout = *layout;
        return true;
    }

    if (name == "cyclelayout") {
        const auto step = parse_step(args);
        if (!step.has_value()) {
            error = "action 'cyclelayout' expects next|prev";
            return false;
        }
        action.kind = ActionKind::CycleLayout;
        action.step = *step;
        return true;
    }

    if (name == "setmfact") {
        const bool relative = !args.empty() && (args.front() == '+' || args.front() == '-');
        const auto number = parse_number(args);
        if (!number.has_value()) {
            error = "action 'setmfact' expects a number";
            return false;
        }
        if (relative) {
            if (*number == 0.0) {
                error = "action 'setmfact' expects a non-zero adjustment";
                return false;
            }
        } else if (*number <= 0.0 || *number >= 1.0) {
            error = "action 'setmfact' expects a value between 0 and 1";
            return false;
        }
        action.kind = ActionKind::SetMFact;
        action.amount = *number;
        action.relative = relative;
        return true;
    }

    if (name == "setnmaster") {
        const bool relative = !args.empty() && (args.front() == '+' || args.front() == '-');
        const auto number = parse_integer(args);
        if (!number.has_value()) {
            error = "action 'setnmaster' expects an integer";
            return false;
        }
        if (relative && *number == 0) {
            error = "action 'setnmaster' expects a non-zero adjustment";
            return false;
        }
        if (!relative && *number < 0) {
            error = "action 'setnmaster' expects a non-negative count";
            return false;
        }
        action.kind = ActionKind::SetNMaster;
        action.amount = static_cast<double>(*number);
        action.relative = relative;
        return true;
    }

    error = "unknown action '" + name + "'";
    return false;
}

bool Parser::parse_tag_ref(std::string_view text, bool allow_next_prev, TagRef& tag,
                           std::string& error) const {
    return parse_tag_ref_with_tags(text, allow_next_prev, result_.config.core.tags, tag, error);
}

bool parse_tag_ref_with_tags(std::string_view text, bool allow_next_prev,
                             const std::vector<std::string>& tags_param, TagRef& tag,
                             std::string& error) {
    const std::vector<std::string>& tags = tags_param;
    text = trim(text);
    if (text.empty()) {
        error = "expected a tag name or number";
        return false;
    }

    if (allow_next_prev) {
        if (equals_ignore_case(text, "next")) {
            tag.kind = TagRef::Kind::Next;
            return true;
        }
        if (equals_ignore_case(text, "prev")) {
            tag.kind = TagRef::Kind::Prev;
            return true;
        }
    }

    const bool numeric =
        std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });

    if (numeric) {
        const auto index = parse_integer(text);
        if (!index.has_value() || *index < 1 ||
            *index > static_cast<long long>(tags.size())) {
            error = "tag '" + std::string(text) + "' is out of range (1-" +
                    std::to_string(tags.size()) + ")";
            return false;
        }
        tag.kind = TagRef::Kind::Mask;
        tag.mask = 1u << static_cast<unsigned>(*index - 1);
        return true;
    }

    const auto found = std::find(tags.begin(), tags.end(), text);
    if (found == tags.end()) {
        error = "unknown tag '" + std::string(text) + "' (configured tags: " +
                join_quoted(tags) + ")";
        return false;
    }
    tag.kind = TagRef::Kind::Mask;
    tag.mask = 1u << static_cast<unsigned>(std::distance(tags.begin(), found));
    return true;
}

std::optional<std::uint32_t> Parser::tag_mask(std::string_view text,
                                              std::string& error) const {
    TagRef tag;
    if (!parse_tag_ref(text, false, tag, error)) {
        return std::nullopt;
    }
    return tag.mask;
}

// ---------------------------------------------------------------------------
// Window rules
// ---------------------------------------------------------------------------

void Parser::parse_rule_field(WindowRule& rule, const Directive& directive) {
    const std::string key = to_lower(directive.key);
    const std::string text = value(directive);

    if (key == "app_id" || key == "title") {
        if (text.empty()) {
            fail(directive.line, "'" + directive.key + "' must not be empty");
            return;
        }
        try {
            const std::regex compiled(text, std::regex::ECMAScript);
            (void)compiled;
        } catch (const std::regex_error& error) {
            fail(directive.line,
                 "invalid regex for '" + directive.key + "': " + error.what());
            return;
        }
        if (key == "app_id") {
            rule.app_id = text;
        } else {
            rule.title = text;
        }
        return;
    }

    if (key == "xwayland" || key == "dialog") {
        bool flag = false;
        if (set_bool(directive, text, flag)) {
            if (key == "xwayland") {
                rule.xwayland = flag;
            } else {
                rule.dialog = flag;
            }
        }
        return;
    }

    if (key == "tags") {
        const auto words = split_words(text);
        if (words.empty()) {
            fail(directive.line, "'tags' requires at least one tag");
            return;
        }
        std::uint32_t mask = 0;
        for (const std::string_view word : words) {
            std::string error;
            const auto bit = tag_mask(word, error);
            if (!bit.has_value()) {
                fail(directive.line, error);
                return;
            }
            mask |= *bit;
        }
        rule.tags = mask;
        return;
    }

    if (key == "output") {
        if (text.empty()) {
            fail(directive.line, "'output' must not be empty");
            return;
        }
        rule.output = text;
        return;
    }

    if (key == "floating" || key == "fullscreen" || key == "focus") {
        bool flag = false;
        if (!set_bool(directive, text, flag)) {
            return;
        }
        if (key == "floating") {
            rule.floating = flag;
        } else if (key == "fullscreen") {
            rule.fullscreen = flag;
        } else {
            rule.focus = flag;
        }
        return;
    }

    if (key == "border_width") {
        int width = 0;
        if (set_int(directive, text, width, 0)) {
            rule.border_width = width;
        }
        return;
    }

    if (key == "size") {
        const auto size = parse_size(text);
        if (!size.has_value()) {
            fail(directive.line, "invalid size '" + text + "' (expected WxH)");
            return;
        }
        rule.size = *size;
        return;
    }

    if (key == "position") {
        if (equals_ignore_case(text, "center")) {
            rule.position = Position{Position::Kind::Center, 0, 0};
            return;
        }
        const auto position = parse_absolute_position(text);
        if (!position.has_value()) {
            fail(directive.line, "invalid position '" + text + "' (expected center or X,Y)");
            return;
        }
        rule.position = *position;
        return;
    }

    unknown_key(directive, "rule");
}

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

bool Parser::claim_key(const std::string& scope, const std::string& key, int line) {
    std::set<std::string>& keys = seen_keys_[scope];
    if (!keys.insert(to_lower(key)).second) {
        fail(line, "duplicate key '" + key + "'");
        return false;
    }
    return true;
}

void Parser::unknown_key(const Directive& directive, std::string_view section) {
    fail(directive.line,
         "unknown key '" + directive.key + "' in [" + std::string(section) + "]");
}

bool Parser::set_bool(const Directive& directive, std::string_view text, bool& field) {
    const auto parsed = parse_bool(text);
    if (!parsed.has_value()) {
        fail(directive.line, "expected a boolean for '" + directive.key + "', got '" +
                                 std::string(trim(text)) + "'");
        return false;
    }
    field = *parsed;
    return true;
}

bool Parser::set_int(const Directive& directive, std::string_view text, int& field,
                     int minimum) {
    const auto parsed = parse_int(text);
    if (!parsed.has_value()) {
        fail(directive.line, "expected an integer for '" + directive.key + "', got '" +
                                 std::string(trim(text)) + "'");
        return false;
    }
    if (*parsed < minimum) {
        fail(directive.line,
             "'" + directive.key + "' must be at least " + std::to_string(minimum));
        return false;
    }
    field = *parsed;
    return true;
}

bool Parser::set_number(const Directive& directive, std::string_view text, double& field,
                        double minimum, double maximum) {
    const auto parsed = parse_number(text);
    if (!parsed.has_value()) {
        fail(directive.line, "expected a number for '" + directive.key + "', got '" +
                                 std::string(trim(text)) + "'");
        return false;
    }
    if (*parsed < minimum || *parsed > maximum) {
        std::ostringstream range;
        range << minimum << " and " << maximum;
        fail(directive.line,
             "'" + directive.key + "' must be between " + range.str());
        return false;
    }
    field = *parsed;
    return true;
}

bool Parser::set_color(const Directive& directive, std::string_view text, Color& field) {
    const auto parsed = parse_color(text);
    if (!parsed.has_value()) {
        fail(directive.line, "expected a colour like #rrggbb for '" + directive.key +
                                 "', got '" + std::string(trim(text)) + "'");
        return false;
    }
    field = *parsed;
    return true;
}

// ---------------------------------------------------------------------------
// Chord helpers
// ---------------------------------------------------------------------------

std::optional<std::uint32_t> modifier_bits(std::string_view text) {
    const std::string value = to_lower(trim(text));
    if (value == "shift") {
        return ModShift;
    }
    if (value == "ctrl" || value == "control") {
        return ModCtrl;
    }
    if (value == "alt" || value == "mod1") {
        return ModAlt;
    }
    if (value == "super" || value == "win" || value == "meta" || value == "mod4" ||
        value == "mod") {
        return ModSuper;
    }
    return std::nullopt;
}

std::optional<MouseChordName> parse_mouse_name(std::string_view text) {
    const std::string value = to_lower(trim(text));

    if (value == "mouseleft") {
        return MouseChordName{ChordType::MouseButton, MouseButton::Left, WheelDirection::Up};
    }
    if (value == "mouseright") {
        return MouseChordName{ChordType::MouseButton, MouseButton::Right, WheelDirection::Up};
    }
    if (value == "mousemiddle") {
        return MouseChordName{ChordType::MouseButton, MouseButton::Middle, WheelDirection::Up};
    }
    if (value == "mouseback") {
        return MouseChordName{ChordType::MouseButton, MouseButton::Back, WheelDirection::Up};
    }
    if (value == "mouseforward") {
        return MouseChordName{ChordType::MouseButton, MouseButton::Forward, WheelDirection::Up};
    }
    if (value == "wheelup") {
        return MouseChordName{ChordType::Wheel, MouseButton::Left, WheelDirection::Up};
    }
    if (value == "wheeldown") {
        return MouseChordName{ChordType::Wheel, MouseButton::Left, WheelDirection::Down};
    }
    if (value == "wheelleft") {
        return MouseChordName{ChordType::Wheel, MouseButton::Left, WheelDirection::Left};
    }
    if (value == "wheelright") {
        return MouseChordName{ChordType::Wheel, MouseButton::Left, WheelDirection::Right};
    }
    return std::nullopt;
}

std::string chord_id(const KeyChord& chord) {
    std::ostringstream out;
    out << static_cast<int>(chord.type) << ':' << chord.modifiers << ':';
    switch (chord.type) {
        case ChordType::Key:
            out << chord.key;
            break;
        case ChordType::MouseButton:
            out << static_cast<int>(chord.button);
            break;
        case ChordType::Wheel:
            out << static_cast<int>(chord.wheel);
            break;
    }
    return out.str();
}

bool parse_chord(std::string_view text, KeyChord& chord, std::string& error) {
    text = trim(text);
    if (text.empty()) {
        error = "empty binding";
        return false;
    }

    std::vector<std::string_view> parts;
    std::size_t position = 0;
    while (true) {
        const auto plus = text.find('+', position);
        parts.push_back(trim(text.substr(
            position, plus == std::string_view::npos ? std::string_view::npos : plus - position)));
        if (plus == std::string_view::npos) {
            break;
        }
        position = plus + 1;
    }

    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        if (parts[i].empty()) {
            error = "empty component in binding";
            return false;
        }
        const auto bits = modifier_bits(parts[i]);
        if (!bits.has_value()) {
            error = "unknown modifier '" + std::string(parts[i]) + "'";
            return false;
        }
        chord.modifiers |= *bits;
    }

    const std::string_view key = parts.back();
    if (key.empty()) {
        error = "empty key in binding";
        return false;
    }
    if (modifier_bits(key).has_value()) {
        error = "modifier '" + std::string(key) + "' used without a key";
        return false;
    }

    if (const auto mouse = parse_mouse_name(key)) {
        chord.type = mouse->type;
        chord.button = mouse->button;
        chord.wheel = mouse->wheel;
        return true;
    }

    if (!is_keysym_name(key)) {
        error = "invalid key name '" + std::string(key) + "'";
        return false;
    }

    chord.type = ChordType::Key;
    chord.key = std::string(key);
    return true;
}

}  // namespace

std::string ParseResult::error_report() const {
    std::ostringstream out;
    for (const Diagnostic& error : errors) {
        out << filename << ':' << error.line << ": " << error.message << '\n';
    }
    return out.str();
}

ParseResult parse_config(std::string_view text, std::string filename) {
    return Parser(text, std::move(filename)).run();
}

std::string layout_name(Layout layout) {
    (void)layout;
    return "tile";
}

bool parse_action_text(std::string_view text, const std::vector<std::string>& tags,
                       Action& action, std::string& error) {
    return parse_action_with_tags(text, tags, action, error);
}

ParseResult load_config(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        ParseResult result;
        result.filename = path;
        result.errors.push_back(Diagnostic{0, "cannot open config file '" + path + "'"});
        return result;
    }

    std::ostringstream contents;
    contents << file.rdbuf();
    return parse_config(contents.str(), path);
}

}  // namespace dayo
