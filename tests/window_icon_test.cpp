// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "xwayland/window_icon.h"

namespace cutefish::xwayland {
namespace {

void append(std::vector<uint32_t> &words, uint32_t width, uint32_t height, uint32_t argb)
{
    words.push_back(width);
    words.push_back(height);
    words.insert(words.end(), size_t(width) * height, argb);
}

TEST(WindowIconTest, PicksTheSmallestImageAtLeastTheSize)
{
    std::vector<uint32_t> words;
    append(words, 16, 16, 0xff000001);
    append(words, 256, 256, 0xff000002);
    append(words, 48, 48, 0xff000003);
    append(words, 32, 32, 0xff000004);

    const ui::Bitmap icon = netWmIcon(words, 40);
    EXPECT_EQ(icon.size(), base::Size(48, 48));
    EXPECT_EQ(icon.pixel(0, 0), 0xff000003u);
}

TEST(WindowIconTest, TakesTheLargestWhenNoneIsLargeEnough)
{
    std::vector<uint32_t> words;
    append(words, 32, 32, 0xff000001);
    append(words, 16, 16, 0xff000002);

    EXPECT_EQ(netWmIcon(words, 128).size(), base::Size(32, 32));
}

TEST(WindowIconTest, PremultipliesTheClientsColours)
{
    std::vector<uint32_t> words;
    append(words, 1, 1, 0x80ff4000);

    EXPECT_EQ(netWmIcon(words, 1).pixel(0, 0), 0x80802000u);
}

TEST(WindowIconTest, KeepsTheImagesBeforeATruncatedOne)
{
    std::vector<uint32_t> words;
    append(words, 16, 16, 0xff000001);
    words.insert(words.end(), {64, 64, 0xff000002});

    EXPECT_EQ(netWmIcon(words, 64).size(), base::Size(16, 16));
}

TEST(WindowIconTest, IsNullWithoutAnImage)
{
    EXPECT_TRUE(netWmIcon({}, 32).isNull());
    const std::vector<uint32_t> empty {0, 16};
    EXPECT_TRUE(netWmIcon(empty, 32).isNull());
    const std::vector<uint32_t> huge {100000, 100000, 0};
    EXPECT_TRUE(netWmIcon(huge, 32).isNull());
}

} // namespace
} // namespace cutefish::xwayland
