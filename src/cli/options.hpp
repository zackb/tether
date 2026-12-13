#pragma once

#include "commands.hpp"

#include <optional>
#include <string>
#include <vector>

namespace tether::cli {

    enum class Takes {
        Nothing,
        Value,        // the next word, unless it is another flag
        AnyValue,     // the next word, even one starting with a dash
        ValueOrStdin, // the next word, or all of stdin when it is missing
        TwoValues,    // a value, then any value
    };

    enum class Daemon { Needed, Unused };

    // One command line option: how --help shows it, and what it does.
    struct Option {
        const char* flags; // every spelling, then its arguments
        const char* desc;
        int (*run)(Client&, const Args&) = nullptr; // null for one that only modifies an action
        Takes takes = Takes::Nothing;
        Daemon daemon = Daemon::Needed;
    };

    // The option a flag names, or null.
    const Option* find_option(const std::string& flag);

    // Fills args from the command line. words[0] is the program name. Returns an
    // exit code when there is nothing to run: --help, --version, or a bad value.
    std::optional<int> parse_args(const std::vector<std::string>& words, Args& args);

    void print_help();

} // namespace tether::cli
