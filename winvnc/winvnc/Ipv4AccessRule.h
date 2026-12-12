// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string_view>

namespace Ipv4AccessRule {
struct Network {
    uint32_t address = 0;
    unsigned bits = 0;
};

inline bool ReadNumber(std::string_view text, unsigned limit, unsigned& value)
{
    if (text.empty() || text.size() > 3 || (text.size() > 1 && text.front() == '0'))
        return false;
    value = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9')
            return false;
        value = value * 10 + (digit - '0');
    }
    return value <= limit;
}

inline bool Parse(std::string_view text, Network& network)
{
    network = {};
    if (text.empty())
        return true;

    const auto slash = text.find('/');
    auto address = text.substr(0, slash);
    unsigned octets = 0;
    while (!address.empty() && octets < 4) {
        const auto dot = address.find('.');
        unsigned octet = 0;
        if (!ReadNumber(address.substr(0, dot), 255, octet))
            return false;
        network.address = (network.address << 8) | octet;
        ++octets;
        if (dot == std::string_view::npos) {
            address = {};
            break;
        }
        address.remove_prefix(dot + 1);
        if (address.empty())
            return false;
    }
    if (!address.empty() || octets == 0)
        return false;
    network.bits = octets * 8;
    network.address <<= 32 - network.bits;
    return slash == std::string_view::npos ||
        (octets == 4 && ReadNumber(text.substr(slash + 1), 32, network.bits));
}

inline bool MatchesNetwork(std::string_view peer, std::string_view rule)
{
    Network network, address;
    if (!Parse(rule, network) || peer.find('/') != std::string_view::npos ||
            !Parse(peer, address) || address.bits != 32)
        return false;
    if (network.bits == 0)
        return true;
    return (address.address >> (32 - network.bits)) == (network.address >> (32 - network.bits));
}
}
