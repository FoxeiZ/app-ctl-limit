#ifndef ZYGISK_THROTTLER_CLI_COMMAND_HPP
#define ZYGISK_THROTTLER_CLI_COMMAND_HPP

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace throttler::cli {

enum class OptionType {
    NONE,
    REQUIRED,
    OPTIONAL
};

struct Option {
    std::string flag;
    std::string short_flag;
    std::string description;
    OptionType type = OptionType::NONE;
    std::string value_hint;
};

class ParsedArgs {
public:
    bool has(const std::string &flag) const;
    std::optional<std::string> get(const std::string &flag) const;
    std::string get_or(const std::string &flag, const std::string &default_val) const;
    std::optional<std::string> package() const;
    const std::vector<std::string> &positionals() const { return positionals_; }

    void set_value(const std::string &flag, const std::string &value);
    void add_positional(const std::string &val) { positionals_.push_back(val); }

private:
    std::unordered_map<std::string, std::string> values_;
    std::vector<std::string> positionals_;
};

class Command {
public:
    using Handler = std::function<int(const ParsedArgs &)>;

    Command(std::string name, std::string description, Handler handler = nullptr);

    Command &add_subcommand(Command subcmd);
    Command &add_option(Option opt);
    Command &add_alias(std::string alias);

    const std::string &name() const { return name_; }
    const std::string &description() const { return description_; }
    const std::vector<Command> &subcommands() const { return subcommands_; }
    const std::vector<Option> &options() const { return options_; }

    void print_help(const std::string &parent_path = "") const;
    int execute(int argc, char **argv, int arg_idx = 1, const std::string &parent_path = "");

private:
    std::string name_;
    std::string description_;
    std::vector<std::string> aliases_;
    std::vector<Option> options_;
    std::vector<Command> subcommands_;
    Handler handler_;

    const Option *find_option(std::string_view token) const;
    Command *find_subcommand(std::string_view token);
};

} // namespace throttler::cli

#endif
