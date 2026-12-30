#pragma once
#include <algorithm>
#include <cctype>
#include <regex>
#include <string>

// A replacement may promote the failed peer's cache, but must not silently
// detach an installation from a separately managed external account directory.
inline bool recoverable_identity_source(const std::string &mode, const std::string &url,
                                        std::string failedAddress, std::string failedHostname) {
    if (mode == "local") return true;
    if (mode != "central") return false;
    std::smatch match;
    if (!std::regex_match(url, match, std::regex("(?:https?://)?([^/:]+)(?::[0-9]+)?(?:/.*)?", std::regex::icase))) return false;
    auto host = match[1].str();
    const auto lower = [](std::string &text) { std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); }); };
    lower(host); lower(failedAddress); lower(failedHostname);
    return host == failedAddress || (!failedHostname.empty() && host == failedHostname);
}
