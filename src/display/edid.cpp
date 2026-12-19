// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/edid.h"

#include "base/hash.h"
#include "base/strings.h"

namespace cutefish::display {

namespace {

bool isAsciiSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

// Latin-1 whitespace at either end, the two non-ASCII spaces included.
std::string_view trimmedLatin1(std::string_view text)
{
    const auto space = [](char c) {
        return isAsciiSpace(c) || static_cast<unsigned char>(c) == 0x85
                || static_cast<unsigned char>(c) == 0xa0;
    };
    while (!text.empty() && space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && space(text.back()))
        text.remove_suffix(1);
    return text;
}

std::string_view trimmedAscii(std::string_view text)
{
    while (!text.empty() && isAsciiSpace(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && isAsciiSpace(text.back()))
        text.remove_suffix(1);
    return text;
}

float edidChromaticityCoord(unsigned highByte, unsigned lowBits)
{
    const unsigned value = (highByte << 2) | (lowBits & 0x3u);
    return static_cast<float>(value) / 1024.0f;
}

} // namespace

EdidInfo parseEdid(std::string_view edid)
{
    EdidInfo info;
    constexpr std::string_view header("\x00\xff\xff\xff\xff\xff\xff\x00", 8);
    if (edid.size() < 128 || edid.substr(0, 8) != header)
        return info;
    unsigned checksum = 0;
    for (size_t i = 0; i < 128; ++i)
        checksum += static_cast<unsigned char>(edid[i]);
    if (checksum & 255)
        return info;

    std::string key(edid.substr(8, 8));
    for (size_t offset = 54; offset + 18 <= 126; offset += 18) {
        if (edid.substr(offset, 4) == std::string_view("\x00\x00\x00\xff", 4))
            key += trimmedAscii(edid.substr(offset + 5, 13));
        if (edid.substr(offset, 5) == std::string_view("\x00\x00\x00\xfc\x00", 5))
            info.model = base::strings::latin1ToUtf8(trimmedLatin1(edid.substr(offset + 5, 13)));
    }
    info.key = base::CryptographicHash::hashHex(
            key, base::CryptographicHash::Algorithm::Sha256);

    // Three 5-bit letters, big endian, 1 for 'A'.
    const unsigned manufacturer = (unsigned(static_cast<unsigned char>(edid[8])) << 8)
            | static_cast<unsigned char>(edid[9]);
    if (manufacturer) {
        for (int shift : {10, 5, 0})
            info.make += char('A' - 1 + ((manufacturer >> shift) & 31));
    }

    // EDID 1.4 byte 23: gamma = (byte + 100) / 100; 0xFF means defined in DI-EXT.
    const unsigned gammaByte = static_cast<unsigned char>(edid[23]);
    if (gammaByte != 0xff)
        info.gamma = static_cast<float>(gammaByte + 100) / 100.0f;

    // EDID 1.4 bytes 25..34: 10-bit CIE 1931 xy chromaticity coordinates.
    const auto byteAt = [&](size_t index) {
        return static_cast<unsigned>(static_cast<unsigned char>(edid[index]));
    };
    const unsigned rgLow = byteAt(25);
    const unsigned bwLow = byteAt(26);
    core::ColorPrimaries primaries {
            {edidChromaticityCoord(byteAt(27), rgLow >> 6),
             edidChromaticityCoord(byteAt(28), rgLow >> 4)},
            {edidChromaticityCoord(byteAt(29), rgLow >> 2),
             edidChromaticityCoord(byteAt(30), rgLow)},
            {edidChromaticityCoord(byteAt(31), bwLow >> 6),
             edidChromaticityCoord(byteAt(32), bwLow >> 4)},
            {edidChromaticityCoord(byteAt(33), bwLow >> 2),
             edidChromaticityCoord(byteAt(34), bwLow)},
    };
    if (primaries.isValid())
        info.primaries = primaries;

    return info;
}

core::ColorDescription colorDescriptionFromEdid(const EdidInfo &edid)
{
    if (!edid.primaries || !edid.primaries->isValid())
        return core::ColorDescription::srgb();
    // Standard sRGB monitors report slight EDID rounding; snap so they stay on the zero-cost path.
    if (edid.primaries->nearlyEquals(core::ColorPrimaries::srgb(), 0.01f))
        return core::ColorDescription::srgb();
    // 10-bit EDID quantization is 1/1024 (~0.001); snap Display P3 panels for exact client match.
    if (edid.primaries->nearlyEquals(core::ColorPrimaries::displayP3(), 0.005f))
        return core::ColorDescription::displayP3();
    if (edid.primaries->nearlyEquals(core::ColorPrimaries::bt2020(), 0.005f))
        return core::ColorDescription::bt2020();
    core::ColorDescription desc = core::ColorDescription::srgb();
    desc.primaries = *edid.primaries;
    desc.namedPrimaries = core::NamedPrimaries::Custom;
    return desc;
}

} // namespace cutefish::display
