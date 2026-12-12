#include "tether/bluetooth/vcard.hpp"
#include "../strings.hpp"

namespace tether::bluetooth {

    std::vector<std::string> vcard_unfold(const std::string& text) {
        std::vector<std::string> lines;
        size_t start = 0;
        while (start <= text.size()) {
            size_t nl = text.find('\n', start);
            std::string line = nl == std::string::npos ? text.substr(start) : text.substr(start, nl - start);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();

            // A leading space or tab means this line continues the previous one.
            if (!line.empty() && (line[0] == ' ' || line[0] == '\t') && !lines.empty())
                lines.back() += line.substr(1);
            else
                lines.push_back(std::move(line));

            if (nl == std::string::npos)
                break;
            start = nl + 1;
        }
        return lines;
    }

    bool vcard_split_property(const std::string& line, std::string& name, std::string& value) {
        size_t colon = line.find(':');
        if (colon == std::string::npos)
            return false;
        std::string left = line.substr(0, colon);
        size_t semi = left.find(';');
        name = upper(trim(semi == std::string::npos ? left : left.substr(0, semi)));
        value = trim(line.substr(colon + 1));
        return !name.empty();
    }

    std::vector<std::string> vcard_n_parts(const std::string& value) {
        std::vector<std::string> parts(1);
        for (size_t i = 0; i < value.size(); ++i) {
            if (value[i] == '\\' && i + 1 < value.size()) {
                parts.back() += value.substr(i, 2);
                ++i;
            } else if (value[i] == ';') {
                parts.emplace_back();
            } else {
                parts.back() += value[i];
            }
        }
        for (auto& part : parts)
            part = trim(vcard_unescape(part));
        return parts;
    }

    std::string vcard_name_from_n(const std::string& value) {
        const auto parts = vcard_n_parts(value);
        const std::string& family = parts[0];
        const std::string given = parts.size() > 1 ? parts[1] : std::string{};
        if (!given.empty() && !family.empty())
            return given + " " + family;
        return given.empty() ? family : given;
    }

    std::string vcard_unescape(const std::string& value) {
        std::string out;
        out.reserve(value.size());
        for (size_t i = 0; i < value.size(); ++i) {
            if (value[i] != '\\' || i + 1 >= value.size()) {
                out += value[i];
                continue;
            }
            switch (value[i + 1]) {
            case 'n':
            case 'N':
                out += '\n';
                break;
            case ',':
                out += ',';
                break;
            case ';':
                out += ';';
                break;
            case '\\':
                out += '\\';
                break;
            default:
                // Not an escape we know; keep both characters verbatim.
                out += value[i];
                out += value[i + 1];
                break;
            }
            ++i;
        }
        return out;
    }

    std::vector<VCard> parse_vcards(const std::string& text) {
        std::vector<VCard> cards;
        if (text.empty())
            return cards;

        VCard current;
        std::string structured_name;
        bool in_card = false;

        auto flush = [&] {
            if (current.name.empty())
                current.name = structured_name;
            if (!current.empty())
                cards.push_back(current);
            current = VCard{};
            structured_name.clear();
        };

        for (const auto& raw : vcard_unfold(text)) {
            const std::string line = trim(raw);
            const std::string token = upper(line);

            if (token == "BEGIN:VCARD") {
                // An unterminated card still yields what it had, rather than
                // being silently merged into the next one.
                if (in_card)
                    flush();
                in_card = true;
                continue;
            }
            if (token == "END:VCARD") {
                if (in_card)
                    flush();
                in_card = false;
                continue;
            }
            if (!in_card)
                continue;

            std::string name, value;
            if (!vcard_split_property(line, name, value) || value.empty())
                continue;

            if (name == "TEL")
                current.tels.push_back(vcard_unescape(value));
            else if (name == "EMAIL")
                current.emails.push_back(vcard_unescape(value));
            else if (name == "FN")
                current.name = vcard_unescape(value);
            else if (name == "N") {
                const auto parts = vcard_n_parts(value);
                current.family = parts[0];
                current.given = parts.size() > 1 ? parts[1] : std::string{};
                structured_name = vcard_name_from_n(value);
            } else if (name == "X-IRMC-CALL-DATETIME") {
                // The call type is the parameter: ";MISSED:" (iOS) or ";TYPE=MISSED:".
                const std::string head = token.substr(0, token.find(':'));
                const size_t semi = head.find(';');
                std::string type = semi == std::string::npos ? std::string{} : trim(head.substr(semi + 1));
                if (type.rfind("TYPE=", 0) == 0)
                    type.erase(0, 5);
                current.call_type = type;
                current.call_time = value;
            }
        }

        if (in_card)
            flush();
        return cards;
    }

} // namespace tether::bluetooth
