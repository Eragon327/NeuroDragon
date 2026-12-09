#include "neurodragon/utils/GpuName.h"

#include <cctype>

namespace neurodragon::utils {

int seriesFromDescription(std::string const& description) {
    std::string upper;
    upper.reserve(description.size());
    for (char const c : description) {
        upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    auto const has = [&upper](char const* needle) { return upper.find(needle) != std::string::npos; };
    // A word, not a substring: "Display ADAPter" contains "ADA", and a virtual or
    // basic display adapter must not read as an Ada card.
    auto const hasWord = [&upper](char const* word) {
        std::size_t const length = std::char_traits<char>::length(word);
        for (std::size_t at = upper.find(word); at != std::string::npos; at = upper.find(word, at + 1)) {
            bool const before = at == 0 || std::isalnum(static_cast<unsigned char>(upper[at - 1])) == 0;
            std::size_t const after = at + length;
            bool const trailing   = after >= upper.size() || std::isalnum(static_cast<unsigned char>(upper[after])) == 0;
            if (before && trailing) {
                return true;
            }
        }
        return false;
    };

    // Marketing names that name the architecture outright win over the number:
    // "RTX 4000 Ada" would otherwise read as a 40 series by accident, and
    // "RTX PRO 6000 Blackwell" has no series digits at all.
    if (hasWord("BLACKWELL")) {
        return 50;
    }
    if (hasWord("ADA")) {
        return 40;
    }
    if (hasWord("AMPERE")) {
        return 30;
    }
    if (hasWord("TURING")) {
        return 20;
    }
    if (has("RTX PRO")) {
        return 50;
    }
    if (has("TITAN RTX")) {
        return 20;
    }

    auto const at = upper.find("RTX ");
    if (at != std::string::npos) {
        std::size_t const model = at + 4;
        // "RTX A4000" / "RTX A6000": the A-series workstations are Ampere; the Ada
        // and Blackwell workstations were already answered by their name.
        if (model < upper.size() && upper[model] == 'A') {
            return 30;
        }
        std::size_t i      = model;
        int         digits = 0;
        int         value  = 0;
        while (i < upper.size() && std::isdigit(static_cast<unsigned char>(upper[i])) != 0 && digits < 4) {
            value = value * 10 + (upper[i] - '0');
            ++i;
            ++digits;
        }
        // A four-digit consumer number: 2060 -> 20, 3070 -> 30, 4070 -> 40, 5070 -> 50.
        if (digits == 4) {
            return value / 1000 * 10;
        }
    }
    // Everything else NVIDIA ships (GTX, MX, Quadro without RTX) is below the first
    // DLSS generation; NR cannot run there and the caller says so.
    if (has("NVIDIA") || has("GEFORCE") || has("QUADRO")) {
        return 10;
    }
    return 0;
}

} // namespace neurodragon::utils
