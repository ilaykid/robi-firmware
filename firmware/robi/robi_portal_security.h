#ifndef ROBI_PORTAL_SECURITY_H_
#define ROBI_PORTAL_SECURITY_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace robi {

inline constexpr std::string_view kPortalCsrfPlaceholder = "__ROBI_CSRF_TOKEN__";

inline char AsciiToLower(char c) {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

inline bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiToLower(a[i]) != AsciiToLower(b[i])) {
            return false;
        }
    }
    return true;
}

inline bool IsUsableDeviceIp(std::string_view ip) {
    return !ip.empty() && ip != "0.0.0.0";
}

// Accepts only exact, case-insensitive matches for "robi.local", "robi",
// device_ip, or ap_ip, optionally followed by ":80".
inline bool IsAllowedPortalHost(std::string_view host_header,
                                std::string_view device_ip,
                                std::string_view ap_ip = {}) {
    if (host_header.empty()) {
        return false;
    }

    std::string_view host = host_header;
    size_t colon = host_header.find(':');
    if (colon != std::string_view::npos) {
        std::string_view port = host_header.substr(colon + 1);
        if (port != "80") {
            return false;
        }
        host = host_header.substr(0, colon);
        if (host.empty()) {
            return false;
        }
    }

    if (AsciiEqualsIgnoreCase(host, "robi.local") || AsciiEqualsIgnoreCase(host, "robi")) {
        return true;
    }
    if (IsUsableDeviceIp(device_ip) && host == device_ip) {
        return true;
    }
    if (IsUsableDeviceIp(ap_ip) && host == ap_ip) {
        return true;
    }
    return false;
}

// Accepts only "http://<allowed-host>" (optional ":80"), with no path, query,
// fragment, or userinfo.
inline bool IsAllowedPortalOrigin(std::string_view origin_header,
                                  std::string_view device_ip,
                                  std::string_view ap_ip = {}) {
    constexpr std::string_view kHttpScheme = "http://";
    if (origin_header.size() <= kHttpScheme.size()) {
        return false;
    }
    if (!AsciiEqualsIgnoreCase(origin_header.substr(0, kHttpScheme.size()), kHttpScheme)) {
        return false;
    }
    std::string_view authority = origin_header.substr(kHttpScheme.size());
    return IsAllowedPortalHost(authority, device_ip, ap_ip);
}

inline std::string FormatCsrfTokenHex(const uint8_t* bytes, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    if (bytes == nullptr || len == 0) {
        return out;
    }
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(bytes[i] >> 4) & 0x0F]);
        out.push_back(kHex[bytes[i] & 0x0F]);
    }
    return out;
}

inline bool ConstantTimeEquals(std::string_view a, std::string_view b) {
    if (a.empty() || a.size() != b.size()) {
        return false;
    }
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<unsigned char>(
            diff | static_cast<unsigned char>(static_cast<unsigned char>(a[i]) ^
                                              static_cast<unsigned char>(b[i])));
    }
    return diff == 0;
}

inline bool SplitPortalHtmlAtToken(std::string_view html_template,
                                   std::string_view placeholder,
                                   std::string_view& prefix_out,
                                   std::string_view& suffix_out) {
    if (placeholder.empty()) {
        return false;
    }
    size_t pos = html_template.find(placeholder);
    if (pos == std::string_view::npos) {
        return false;
    }
    prefix_out = html_template.substr(0, pos);
    suffix_out = html_template.substr(pos + placeholder.size());
    return true;
}

inline std::string RenderPortalHtmlWithCsrfToken(std::string_view html_template,
                                                 std::string_view csrf_token,
                                                 std::string_view placeholder = kPortalCsrfPlaceholder) {
    std::string_view prefix;
    std::string_view suffix;
    if (!SplitPortalHtmlAtToken(html_template, placeholder, prefix, suffix)) {
        return std::string(html_template);
    }
    std::string out;
    out.reserve(prefix.size() + csrf_token.size() + suffix.size());
    out.append(prefix);
    out.append(csrf_token);
    out.append(suffix);
    return out;
}

// Strict ASCII YYYY-MM-DD calendar date validation.
inline bool IsValidIsoDateYyyyMmDd(std::string_view s) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') {
        return false;
    }
    auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    for (size_t i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            continue;
        }
        if (!is_digit(s[i])) {
            return false;
        }
    }
    int year = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
    int month = (s[5] - '0') * 10 + (s[6] - '0');
    int day = (s[8] - '0') * 10 + (s[9] - '0');
    if (year < 1970 || month < 1 || month > 12 || day < 1) {
        return false;
    }
    static constexpr int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = kDaysInMonth[month - 1];
    bool leap = (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0));
    if (month == 2 && leap) {
        max_day = 29;
    }
    return day <= max_day;
}

}  // namespace robi

#endif  // ROBI_PORTAL_SECURITY_H_
