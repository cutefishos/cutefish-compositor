// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>
#include <string>

#include "base/file.h"
#include "display/display_preferences.h"

using namespace cutefish;

namespace {

class DisplayPreferencesTest : public ::testing::Test
{
protected:
    std::string path() const { return m_directory.path() + "/display.json"; }

private:
    base::file::TemporaryDirectory m_directory {std::filesystem::temp_directory_path().string()};
};

display::HardwareSnapshot hardware()
{
    display::DisplaySnapshot display;
    display.sessionId = display::DisplayId("output-a");
    display.persistentKey = "edid-a";
    display.portKey = "port-a";
    display.connectorName = "eDP-1";
    display.devicePath = "/dev/dri/card0";
    display.physicalSizeMm = base::Size(300, 190);
    display.modes = {{base::Size(1920, 1080), 60000, 148500, 2020, 1130, 0, "mode", true}};
    display.currentMode = display.modes.front();
    return {"instance", "seat0", 1, {display}};
}

display::DisplayConfiguration configuration(const display::HardwareSnapshot &hardware)
{
    display::DisplayConfiguration result;
    result.base = {hardware.compositorInstanceId, hardware.topologyGeneration, 1};
    result.primary = display::DisplayId("output-a");
    result.displays = {{result.primary, true, hardware.displays.front().modes.front(),
                        *compositor::OutputScale::fromNumerator(150),
                        display::DisplayRotation::Normal}};
    return result;
}

} // namespace

TEST_F(DisplayPreferencesTest, SavedFileKeepsItsFormat)
{
    const auto snapshot = hardware();
    ASSERT_TRUE(display::DisplayPreferences(path()).save(snapshot, configuration(snapshot)));
    EXPECT_EQ(base::file::read(path()).value_or(""),
              R"({
    "monitors": {
        "edid-a": {
            "mode": {
                "flags": 0,
                "height": 1080,
                "horizontalTotal": 2020,
                "name": "mode",
                "pixelClockKHz": 148500,
                "refreshMilliHz": 60000,
                "verticalTotal": 1130,
                "width": 1920
            },
            "preferredPort": "port-a",
            "rotation": 0,
            "scale120": 150
        }
    },
    "topologies": {
        "edid-a": {
            "enabled": [
                "edid-a"
            ],
            "mirrorGroups": [
            ],
            "placements": [
            ],
            "primary": "edid-a"
        }
    },
    "version": 2
}
)");
}

TEST_F(DisplayPreferencesTest, RestoresWhatItSaved)
{
    const auto snapshot = hardware();
    display::DisplayPreferences preferences(path());
    ASSERT_TRUE(preferences.save(snapshot, configuration(snapshot)));
    const auto restored = preferences.restore(snapshot, 4);
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->displays.size(), 1u);
    EXPECT_EQ(restored->displays.front().scale.numerator(), 150u);
    EXPECT_EQ(restored->primary, display::DisplayId("output-a"));
    EXPECT_EQ(restored->base.appliedRevision, 4u);
    EXPECT_EQ(preferences.persistentKeys(), std::vector<std::string> {"edid-a"});
}

TEST_F(DisplayPreferencesTest, FractionalNumbersFallBack)
{
    ASSERT_TRUE(base::file::writeAtomically(path(), R"({"version": 2.0,
        "monitors": {"edid-a": {"scale120": 150.5, "rotation": 1}},
        "topologies": {"edid-a": {"enabled": ["edid-a"], "primary": "edid-a"}}})"));
    const auto restored = display::DisplayPreferences(path()).restore(hardware(), 1);
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->displays.size(), 1u);
    EXPECT_EQ(restored->displays.front().scale.numerator(), 180u);
    EXPECT_EQ(restored->displays.front().rotation, display::DisplayRotation::Rotate90);
}

TEST_F(DisplayPreferencesTest, PristineStartupProofChangesOnAnyHistory)
{
    display::DisplayPreferences preferences(path());
    const auto absent = preferences.pristineStartupProof();
    ASSERT_TRUE(absent);
    EXPECT_EQ(preferences.pristineStartupProof(), absent);
    ASSERT_TRUE(base::file::writeAtomically(path(), R"({"version":2,"monitors":{},"topologies":{}})"));
    const auto empty = preferences.pristineStartupProof();
    ASSERT_TRUE(empty);
    EXPECT_NE(empty, absent);
    EXPECT_EQ(preferences.pristineStartupProof(), empty);
    // The exact bytes/identity are compared even for equivalent empty files.
    ASSERT_TRUE(base::file::writeAtomically(path(), R"({"topologies":{},"monitors":{},"version":2})"));
    const auto reordered = preferences.pristineStartupProof();
    ASSERT_TRUE(reordered);
    EXPECT_NE(reordered, empty);
    const auto h = hardware();
    ASSERT_TRUE(preferences.save(h, configuration(h)));
    EXPECT_FALSE(preferences.pristineStartupProof());
}

TEST_F(DisplayPreferencesTest, AnyOldAliasOrTopologyOnlyRecordBlocksStartupPreference)
{
    display::DisplayPreferences preferences(path());
    for (const std::string bytes : {
            R"({"version":2,"monitors":{"edid:old@/dev/dri/card0/eDP-1":{}},"topologies":{}})",
            R"({"version":2,"monitors":{"session:eDP-1":{}},"topologies":{}})",
            R"({"version":2,"monitors":{},"topologies":{"session:eDP-1@port:eDP-1":{"enabled":[]}}})",
            R"({"version":2,"monitors":{"unrelated-monitor":{}},"topologies":{}})"}) {
        ASSERT_TRUE(base::file::writeAtomically(path(), bytes));
        EXPECT_FALSE(preferences.pristineStartupProof()) << bytes;
        EXPECT_EQ(base::file::read(path()), bytes);
    }
}

TEST_F(DisplayPreferencesTest, AmbiguousAndUnsupportedHistoryDoesNotProveAbsence)
{
    display::DisplayPreferences preferences(path());
    for (const std::string bytes : {
            "", "{", R"({"version":1,"monitors":{},"topologies":{}})",
            R"({"version":2,"monitors":[],"topologies":{}})",
            R"({"version":2,"monitors":{"old":{}},"monitors":{},"topologies":{}})",
            R"({"version":2,"monitors":{},"topologies":{},"unexpected":0})"}) {
        ASSERT_TRUE(base::file::writeAtomically(path(), bytes));
        EXPECT_FALSE(preferences.pristineStartupProof()) << bytes;
    }
    ASSERT_TRUE(base::file::writeAtomically(path(), std::string(1024 * 1024 + 1, ' ')));
    EXPECT_FALSE(preferences.pristineStartupProof());
}

TEST_F(DisplayPreferencesTest, NonregularSymlinkAndUnreadablePreferencesAreNotPristine)
{
    const auto file = path();
    display::DisplayPreferences preferences(file);
    ASSERT_EQ(::mkfifo(file.c_str(), 0600), 0);
    EXPECT_FALSE(preferences.pristineStartupProof());
    ASSERT_TRUE(std::filesystem::remove(file));
    const auto target = file + ".target";
    ASSERT_TRUE(base::file::writeAtomically(target,
            R"({"version":2,"monitors":{},"topologies":{}})"));
    std::filesystem::create_symlink(target, file);
    EXPECT_FALSE(preferences.pristineStartupProof());
    ASSERT_TRUE(std::filesystem::remove(file));
    std::filesystem::create_symlink(file + ".missing", file);
    EXPECT_FALSE(preferences.pristineStartupProof());
    ASSERT_TRUE(std::filesystem::remove(file));
    ASSERT_TRUE(base::file::writeAtomically(file,
            R"({"version":2,"monitors":{},"topologies":{}})"));
    ASSERT_EQ(::chmod(file.c_str(), 0000), 0);
    if (::geteuid() != 0)
        EXPECT_FALSE(preferences.pristineStartupProof());
    EXPECT_EQ(::chmod(file.c_str(), 0600), 0);
}

TEST_F(DisplayPreferencesTest, ParentTraversalNeverProvesAbsenceForANormalizedPath)
{
    const auto pathParent = std::filesystem::path(path()).parent_path();
    const auto sub = pathParent / "sub";
    ASSERT_TRUE(std::filesystem::create_directory(sub));
    const auto link = pathParent / "link";
    std::filesystem::create_symlink(sub, link);
    display::DisplayPreferences throughParent((link / ".." / "display.json").string());
    EXPECT_FALSE(throughParent.pristineStartupProof());
}
