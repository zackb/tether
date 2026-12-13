#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace tether::cli {

    // Columns of the terminal on stdout, or 80.
    size_t term_width();

    // Breaks text on spaces into lines of at most width columns.
    std::vector<std::string> wrap(const std::string& text, size_t width);

    const char* yn(bool v);

    // Local "YYYY-MM-DD HH:MM", or empty for a time that is not set.
    std::string format_time(int64_t epoch);

    using Field = std::pair<std::string, std::string>;

    // Label/value rows aligned on a column derived from the widest translated label.
    void print_fields(const std::vector<Field>& rows);

} // namespace tether::cli
