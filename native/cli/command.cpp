#include "command.hpp"

#include <algorithm>
#include <cstdlib>
#include <iomanip>
#include <iostream>

namespace throttler::cli {

static bool is_negative_number(std::string_view s) {
    if (s.size() < 2 || s[0] != '-') {
        return false;
    }

    std::string value(s);
    char *end = nullptr;
    std::strtod(value.c_str(), &end);
    return end == value.c_str() + value.size();
}

static bool looks_like_option(std::string_view s) {
    if (s.size() < 2 || s[0] != '-') {
        return false;
    }

    if (is_negative_number(s)) {
        return false;
    }
    return true;
}

bool ParsedArgs::has(const std::string &flag) const {
    return values_.find(flag) != values_.end();
}

std::optional<std::string> ParsedArgs::get(const std::string &flag) const {
    auto it = values_.find(flag);
    if (it != values_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::string ParsedArgs::get_or(const std::string &flag, const std::string &default_val) const {
    auto it = values_.find(flag);
    if (it != values_.end()) {
        return it->second;
    }
    return default_val;
}

std::optional<std::string> ParsedArgs::package() const {
    auto it = values_.find("--package");
    if (it != values_.end()) {
        return it->second;
    }
    it = values_.find("-p");
    if (it != values_.end()) {
        return it->second;
    }
    return std::nullopt;
}

void ParsedArgs::set_value(const std::string &flag, const std::string &value) {
    values_[flag] = value;
}

Command::Command(std::string name, std::string description, Handler handler)
    : name_(std::move(name))
    , description_(std::move(description))
    , handler_(std::move(handler)) { }

Command &Command::add_subcommand(Command subcmd) {
    subcommands_.push_back(std::move(subcmd));
    return *this;
}

Command &Command::add_option(Option opt) {
    options_.push_back(std::move(opt));
    return *this;
}

Command &Command::add_alias(std::string alias) {
    aliases_.push_back(std::move(alias));
    return *this;
}

const Option *Command::find_option(std::string_view token) const {
    for (const auto &opt : options_) {
        if (opt.flag == token || (!opt.short_flag.empty() && opt.short_flag == token)) {
            return &opt;
        }
    }
    return nullptr;
}

Command *Command::find_subcommand(std::string_view token) {
    for (auto &sub : subcommands_) {
        if (sub.name_ == token) {
            return &sub;
        }
        for (const auto &alias : sub.aliases_) {
            if (alias == token) {
                return &sub;
            }
        }
    }
    return nullptr;
}

static void print_aligned_item(const std::string &prefix, const std::string &desc, size_t pad) {
    std::cout << "  " << std::left << std::setw(static_cast<int>(pad)) << prefix << " " << desc << "\n";
}

void Command::print_help(const std::string &parent_path) const {
    std::string full_name = parent_path.empty() ? name_ : (parent_path + " " + name_);

    if (!subcommands_.empty()) {
        std::cout << "Usage: " << full_name << " <subcommand> [options]\n";
    } else {
        std::cout << "Usage: " << full_name << " [options]\n";
    }

    if (!description_.empty()) {
        std::cout << "\n"
                  << description_ << "\n";
    }

    if (!subcommands_.empty()) {
        std::cout << "\nSubcommands:\n";
        size_t pad = 16;
        for (const auto &sub : subcommands_) {
            pad = std::max(pad, sub.name_.length() + 2);
        }
        for (const auto &sub : subcommands_) {
            print_aligned_item(sub.name_, sub.description_, pad);
        }
    }

    std::cout << "\nOptions:\n";
    size_t opt_pad = 24;
    for (const auto &opt : options_) {
        std::string label;
        if (!opt.short_flag.empty()) {
            label = opt.short_flag + ", " + opt.flag;
        } else {
            label = opt.flag;
        }
        if (!opt.value_hint.empty()) {
            label += " " + opt.value_hint;
        }
        opt_pad = std::max(opt_pad, label.length() + 2);
    }
    opt_pad = std::max(opt_pad, size_t(12));

    for (const auto &opt : options_) {
        std::string label;
        if (!opt.short_flag.empty()) {
            label = opt.short_flag + ", " + opt.flag;
        } else {
            label = opt.flag;
        }
        if (!opt.value_hint.empty()) {
            label += " " + opt.value_hint;
        }
        print_aligned_item(label, opt.description, opt_pad);
    }
    print_aligned_item("-h, --help", "Show this help message", opt_pad);
}

int Command::execute(int argc, char **argv, int arg_idx, const std::string &parent_path) {
    std::string current_path = parent_path.empty() ? name_ : (parent_path + " " + name_);

    // check if help requested before any subcommands
    if (arg_idx < argc) {
        std::string token = argv[arg_idx];
        if (token == "-h" || token == "--help") {
            print_help(parent_path);
            return 0;
        }

        Command *sub = find_subcommand(token);
        if (sub) {
            return sub->execute(argc, argv, arg_idx + 1, current_path);
        }
    }

    // if command has subcommands but no match was found
    if (!subcommands_.empty() && handler_ == nullptr) {
        if (arg_idx >= argc) {
            print_help(parent_path);
            return 0;
        }
        std::cerr << "error: unknown subcommand '" << argv[arg_idx] << "' for '" << current_path << "'\n\n";
        print_help(parent_path);
        return 1;
    }

    // parse options for this command
    ParsedArgs parsed;
    bool end_of_options = false;
    for (int i = arg_idx; i < argc; ++i) {
        std::string arg = argv[i];
        if (!end_of_options && (arg == "-h" || arg == "--help")) {
            print_help(parent_path);
            return 0;
        }

        if (!end_of_options && arg == "--") {
            end_of_options = true;
            continue;
        }

        if (!end_of_options && looks_like_option(arg)) {
            std::string key = arg;
            std::string inline_val;
            bool has_inline = false;
            size_t eq = arg.find('=');
            if (eq != std::string::npos) {
                key = arg.substr(0, eq);
                inline_val = arg.substr(eq + 1);
                has_inline = true;
            }

            const Option *opt = find_option(key);
            if (!opt) {
                std::cerr << "error: unrecognized option '" << arg << "' for '" << current_path << "'\n\n";
                print_help(parent_path);
                return 1;
            }

            if (parsed.has(opt->flag)) {
                std::cerr << "error: option '" << key << "' was specified more than once\n";
                return 1;
            }

            if (opt->type == OptionType::NONE) {
                if (has_inline) {
                    std::cerr << "error: option '" << key << "' does not accept a value\n";
                    return 1;
                }
                parsed.set_value(opt->flag, "true");
                if (!opt->short_flag.empty()) {
                    parsed.set_value(opt->short_flag, "true");
                }
            } else if (opt->type == OptionType::REQUIRED) {
                std::string val;
                if (has_inline) {
                    val = inline_val;
                } else if (i + 1 < argc) {
                    std::string next_tok = argv[i + 1];
                    std::string next_key = next_tok;
                    size_t next_eq = next_tok.find('=');
                    if (next_eq != std::string::npos) {
                        next_key = next_tok.substr(0, next_eq);
                    }
                    bool next_is_known_flag = (next_tok == "-h" || next_tok == "--help" ||
                                               next_tok == "--" || find_option(next_key) != nullptr);
                    if (next_is_known_flag) {
                        std::cerr << "error: option '" << key << "' requires a value\n";
                        return 1;
                    }
                    val = argv[++i];
                } else {
                    std::cerr << "error: option '" << key << "' requires a value\n";
                    return 1;
                }
                parsed.set_value(opt->flag, val);
                if (!opt->short_flag.empty()) {
                    parsed.set_value(opt->short_flag, val);
                }
            } else if (opt->type == OptionType::OPTIONAL) {
                std::string val = "true";
                if (has_inline) {
                    val = inline_val;
                } else if (i + 1 < argc && !looks_like_option(argv[i + 1])) {
                    std::string_view next_tok = argv[i + 1];
                    // avoid swallowing a positional Android package name (e.g. com.example.game)
                    bool has_pkg_already = !parsed.positionals().empty() || parsed.package().has_value();
                    bool looks_like_pkg = (next_tok.find('.') != std::string_view::npos);
                    if (has_pkg_already || !looks_like_pkg) {
                        val = argv[++i];
                    }
                }
                parsed.set_value(opt->flag, val);
                if (!opt->short_flag.empty()) {
                    parsed.set_value(opt->short_flag, val);
                }
            }
        } else {
            if (!parsed.positionals().empty()) {
                std::cerr << "error: unexpected positional argument '" << arg
                          << "' for '" << current_path << "'\n";
                return 1;
            }
            parsed.add_positional(arg);
        }
    }

    if (handler_) {
        return handler_(parsed);
    }

    print_help(parent_path);
    return 0;
}

} // namespace throttler::cli
