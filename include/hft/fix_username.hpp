#pragma once
// Derive the FIX tag 553 Username from a SenderCompID.
//
// cFIX SenderCompIDs are "<env>.<venue>.<account>" (e.g.
// demo.b2prime.5169647, live4.icmarkets.6199021). Tag 553 must equal the
// account, or the server rejects the Logon with "Username does not match
// SenderCompID". This returns the trailing dot-separated token when it is
// all digits, else an empty string (so the caller keeps the field editable).

#include <string>
#include <string_view>

namespace hft {

inline std::string fix_username_from_sender(std::string_view sender) {
    const std::size_t dot = sender.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= sender.size())
        return {};
    const std::string_view tail = sender.substr(dot + 1);
    for (const char c : tail)
        if (c < '0' || c > '9') return {};
    return std::string(tail);
}

} // namespace hft
