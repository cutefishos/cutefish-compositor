// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>

#include "core/preferences.h"
#include "input_test_util.h"
#include "wm/effect_preferences.h"

using namespace cutefish;

namespace {

void write(const std::string &path, const std::string &text, std::filesystem::file_time_type modified)
{
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream(path) << text;
    std::filesystem::last_write_time(path, modified);
}

TEST(EffectPreferences, AreReadAgainOnlyWhenTheFileChanges)
{
    input_test::TemporaryDirectory directory;
    setConfigHomeForTesting(directory.path());
    const std::string file = preferencesFile("compositor");
    const auto earlier = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(10);
    write(file, "[Effects]\nGenieDuration=700\n", earlier);
    const wm::EffectPreferences &first = wm::effectPreferences();
    EXPECT_EQ(first.genieDurationMs, 700);

    // Same time stamp: not read again.
    write(file, "[Effects]\nGenieDuration=900\n", earlier);
    EXPECT_EQ(wm::effectPreferences().genieDurationMs, 700);

    write(file, "[Effects]\nGenieDuration=900\n", std::filesystem::file_time_type::clock::now());
    EXPECT_EQ(wm::effectPreferences().genieDurationMs, 900);
    setConfigHomeForTesting({});
}

} // namespace
