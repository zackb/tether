#include "output.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <sstream>
#include <sys/ioctl.h>
#include <tether/i18n.hpp>
#include <unistd.h>

namespace tether::cli {

    size_t term_width() {
        struct winsize ws{};
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 20)
            return ws.ws_col;
        return 80;
    }

    // greedy wrap on spaces. Scripts that do not space-separate words
    // (CJK) yield one long line and fall through to the terminal's own soft wrap.
    std::vector<std::string> wrap(const std::string& text, size_t width) {
        std::vector<std::string> out;
        std::istringstream words(text);
        std::string word, line;
        while (words >> word) {
            if (!line.empty() && display_width(line) + 1 + display_width(word) > width) {
                out.push_back(line);
                line.clear();
            }
            line += line.empty() ? word : " " + word;
        }
        if (!line.empty())
            out.push_back(line);
        return out;
    }

    const char* yn(bool v) { return v ? _("yes") : _("no"); }

    std::string format_time(int64_t epoch) {
        if (epoch <= 0)
            return "";
        std::time_t t = static_cast<std::time_t>(epoch);
        std::tm tm{};
        localtime_r(&t, &tm);
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
        return buf;
    }

    void print_fields(const std::vector<Field>& rows) {
        size_t col = 0;
        for (const auto& r : rows)
            col = std::max(col, display_width(r.first));

        const std::string indent(col + 3, ' ');
        for (const auto& r : rows) {
            const std::string pad(col - display_width(r.first), ' ');
            std::istringstream lines(r.second);
            std::string line;
            bool first = true;
            while (std::getline(lines, line)) {
                if (first) {
                    fprintf(stdout, "%s:%s  %s\n", r.first.c_str(), pad.c_str(), line.c_str());
                    first = false;
                } else {
                    fprintf(stdout, "%s%s\n", indent.c_str(), line.c_str());
                }
            }
            if (first)
                fprintf(stdout, "%s:\n", r.first.c_str());
        }
    }

} // namespace tether::cli
