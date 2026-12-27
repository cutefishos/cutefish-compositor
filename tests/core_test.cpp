// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include <unistd.h>

#include <gtest/gtest.h>

#include "base/paths.h"
#include "core/compositor_options.h"
#include "core/logging.h"
#include "core/preferences.h"
#include "core/process_environment.h"

namespace cutefish {
namespace {

std::optional<core::CompositorOptions> parse(std::vector<std::string> arguments)
{
    arguments.insert(arguments.begin(), "cutefish-compositor");
    std::vector<char *> argv;
    for (std::string &argument : arguments)
        argv.push_back(argument.data());
    argv.push_back(nullptr);
    return core::CompositorOptions::parse(int(arguments.size()), argv.data());
}

TEST(CompositorOptionsTest, Defaults)
{
    const auto options = parse({});
    ASSERT_TRUE(options);
    EXPECT_EQ(options->socketName, "");
    EXPECT_FALSE(options->noDrm);
    EXPECT_EQ(options->headlessOutputs, 1);
    EXPECT_EQ(options->readyFd, -1);
    EXPECT_EQ(options->scale.numerator(), 120u);
    EXPECT_EQ(options->displayConfigService, "org.cutefish.DisplayConfig");
    EXPECT_TRUE(options->clipboardClients.empty());
    EXPECT_FALSE(options->adaptiveGlassQuality);
    EXPECT_EQ(options->backdropScratchCacheCapBytes, 0u);
    EXPECT_TRUE(options->logRules.empty());
}

TEST(CompositorOptionsTest, ReadsValuesAndRepeats)
{
    const auto options = parse({"--socket", "wayland-9", "--no-drm", "--headless-outputs=3",
                                "--scale", "1.5", "--capture-client", "/a", "--capture-client=/b",
                                "--login", "--input-method", "fcitx5", "--log-rules",
                                "cutefish.drm.debug=true"});
    ASSERT_TRUE(options);
    EXPECT_EQ(options->socketName, "wayland-9");
    EXPECT_TRUE(options->noDrm);
    EXPECT_EQ(options->headlessOutputs, 3);
    EXPECT_EQ(options->scale.numerator(), 180u);
    EXPECT_EQ(options->captureClients, (std::vector<std::string> {"/a", "/b"}));
    EXPECT_TRUE(options->login);
    EXPECT_EQ(options->inputMethodId, "fcitx5");
    EXPECT_EQ(options->logRules, "cutefish.drm.debug=true");
}

TEST(CompositorOptionsTest, OnlyThePortalBackendCapturesByItsPath)
{
    const auto defaults = parse({});
    ASSERT_TRUE(defaults);
    EXPECT_EQ(core::captureExecutables(*defaults), (std::vector<std::string> {CUTEFISH_PORTAL_BACKEND}));
    const auto added = parse({"--capture-client", "/a"});
    ASSERT_TRUE(added);
    const std::vector<std::string> executables = core::captureExecutables(*added);
    EXPECT_EQ(executables, (std::vector<std::string> {CUTEFISH_PORTAL_BACKEND, "/a"}));
    for (const std::string &tool : {std::string(CUTEFISH_BINDIR "/cutefish-screenshot"),
                                    std::string(CUTEFISH_SCREEN_RECORDER)})
        EXPECT_EQ(std::find(executables.begin(), executables.end(), tool), executables.end()) << tool;
}

TEST(CompositorOptionsTest, RejectsInvalidValues)
{
    EXPECT_FALSE(parse({"--scale", "5"}));
    EXPECT_FALSE(parse({"--scale", "1,5"}));
    EXPECT_FALSE(parse({"--no-drm", "--headless-outputs", "0"}));
    EXPECT_FALSE(parse({"--no-drm", "--headless-outputs", "17"}));
    EXPECT_FALSE(parse({"--ready-fd", "2"}));
    EXPECT_FALSE(parse({"--ready-fd", "x"}));
    EXPECT_TRUE(parse({"--headless-outputs", "0"}));
}

TEST(CompositorOptionsTest, DistinguishesAutomaticAndExplicitDisplayRate)
{
    const auto autoRate = parse({});
    ASSERT_TRUE(autoRate);
    EXPECT_FALSE(autoRate->frameRateCapHz);
    for (const auto &[value, expected] :
         std::vector<std::pair<std::string, double>> {{"0", 0}, {"1", 1}, {"59.94", 59.94}, {"1000", 1000}}) {
        const auto options = parse({"--frame-rate-cap-hz", value});
        ASSERT_TRUE(options);
        EXPECT_EQ(options->frameRateCapHz, expected);
    }
    for (const auto *invalid : {"-1", "0.000001", "1001", "nan", "inf", "4oops"})
        EXPECT_FALSE(parse({"--frame-rate-cap-hz", invalid})) << invalid;
}

TEST(CompositorOptionsTest, LowerNativeRefreshIsAnExplicitStartupOption)
{
    ASSERT_TRUE(parse({}));
    EXPECT_FALSE(parse({})->preferLowRefreshOnStartup);
    const auto opt = parse({"--prefer-low-refresh-on-startup"});
    ASSERT_TRUE(opt);
    EXPECT_TRUE(opt->preferLowRefreshOnStartup);
    // The option never creates a DRM route for headless or greeter mode.
    const auto headless = parse({"--no-drm", "--prefer-low-refresh-on-startup"});
    ASSERT_TRUE(headless);
    EXPECT_TRUE(headless->noDrm);
}

TEST(CompositorOptionsTest, NativeRefreshExperimentsAreMutuallyExclusive)
{
    const auto lower = parse({"--prefer-low-refresh-on-startup"});
    const auto variable = parse({"--experimental-vrr"});
    ASSERT_TRUE(lower);
    ASSERT_TRUE(variable);
    EXPECT_TRUE(lower->preferLowRefreshOnStartup);
    EXPECT_FALSE(lower->experimentalVrr);
    EXPECT_TRUE(variable->experimentalVrr);
    EXPECT_FALSE(variable->preferLowRefreshOnStartup);
    EXPECT_FALSE(parse({"--prefer-low-refresh-on-startup", "--experimental-vrr"}));
    EXPECT_FALSE(parse({"--experimental-vrr", "--prefer-low-refresh-on-startup"}));
    EXPECT_FALSE(parse({"--no-drm", "--prefer-low-refresh-on-startup", "--experimental-vrr"}));
}

TEST(CompositorOptionsTest, AdaptiveGlassQualityIsOptIn)
{
    const auto options = parse({"--adaptive-glass-quality"});
    ASSERT_TRUE(options);
    EXPECT_TRUE(options->adaptiveGlassQuality);
}

TEST(CompositorOptionsTest, BackdropScratchCacheCapUsesBoundedMiB)
{
    for (unsigned value : {0u, 96u, 4096u}) {
        const auto options = parse({"--backdrop-scratch-cache-mib=" + std::to_string(value)});
        ASSERT_TRUE(options);
        EXPECT_EQ(options->backdropScratchCacheCapBytes, uint64_t(value) << 20);
    }
    for (const char *invalid : {"-1", "+1", "4097", "1.5", "64MiB", "0x20", "NaN",
                                "999999999999999999999", " 1", "1 "})
        EXPECT_FALSE(parse({"--backdrop-scratch-cache-mib=" + std::string(invalid)})) << invalid;

    const auto combined = parse({"--backdrop-scratch-cache-mib=96", "--frame-rate-cap-hz=0"});
    ASSERT_TRUE(combined);
    EXPECT_EQ(combined->backdropScratchCacheCapBytes, uint64_t(96) << 20);
    EXPECT_EQ(combined->frameRateCapHz, 0.0);
}

TEST(CompositorOptionsTest, StatsIntervalIsOptInBoundedAndDrmOnly)
{
    ASSERT_TRUE(parse({}));
    EXPECT_EQ(parse({})->statsIntervalMs, 0u);
    for (unsigned value : {0u, 1000u, 2345u, 60000u}) {
        const auto options = parse({"--stats-interval-ms=" + std::to_string(value)});
        ASSERT_TRUE(options);
        EXPECT_EQ(options->statsIntervalMs, value);
    }
    for (const char *invalid : {"-1", "+1000", "1", "999", "60001", "1.5", "1000ms",
                                "0x10", "NaN", "999999999999999999999", " 1000", "1000 "})
        EXPECT_FALSE(parse({"--stats-interval-ms=" + std::string(invalid)})) << invalid;
    const auto headless = parse({"--no-drm", "--stats-interval-ms=0"});
    ASSERT_TRUE(headless);
    EXPECT_EQ(headless->statsIntervalMs, 0u);
    EXPECT_FALSE(parse({"--no-drm", "--stats-interval-ms=1000"}));
}

TEST(CompositorOptionsTest, ExperimentalVrrRequiresExplicitOptIn)
{
    const auto defaults = parse({});
    ASSERT_TRUE(defaults);
    EXPECT_FALSE(defaults->experimentalVrr);
    const auto opted = parse({"--experimental-vrr"});
    ASSERT_TRUE(opted);
    EXPECT_TRUE(opted->experimentalVrr);
}

TEST(CompositorOptionsTest, TakesTheReadyDescriptor)
{
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    const int fd = fds[1] >= 3 ? fds[1] : -1;
    ASSERT_GE(fd, 3);
    const auto options = parse({"--ready-fd", std::to_string(fd)});
    ASSERT_TRUE(options);
    EXPECT_EQ(options->readyFd, fd);
    close(fds[0]);
    close(fds[1]);
}

TEST(LoggingTest, RulesReachTheCategories)
{
    EXPECT_TRUE(cfDrm.isEnabled(base::LogLevel::Info));
    EXPECT_FALSE(cfDrm.isEnabled(base::LogLevel::Debug));

    core::setLoggingRules("cutefish.drm.debug=true;cutefish.scene=false");
    EXPECT_TRUE(cfDrm.isEnabled(base::LogLevel::Debug));
    EXPECT_FALSE(cfScene.isEnabled(base::LogLevel::Warning));

    core::setLoggingRules("");
    EXPECT_FALSE(cfDrm.isEnabled(base::LogLevel::Debug));
    EXPECT_TRUE(cfScene.isEnabled(base::LogLevel::Warning));
}

TEST(LoggingTest, TheMacroWritesOneLine)
{
    std::vector<std::string> lines;
    base::logging::setHandler([&](const base::LogCategory &category, base::LogLevel level,
                                  std::string_view message) {
        lines.push_back(base::logging::formatLine(category, level, message));
    });
    CF_INFO(cfWayland) << "started" << 3;
    base::logging::setHandler(nullptr);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines.front(), "cutefish.wayland: started 3");
}

TEST(PreferencesTest, TestsWriteUnderTheirOwnConfigHome)
{
    const std::string scratch = std::filesystem::path(preferencesDirectory()).parent_path();
    EXPECT_NE(scratch, base::paths::configHome());

    setConfigHomeForTesting("/tmp/cutefish-core-test");
    EXPECT_EQ(preferencesDirectory(), "/tmp/cutefish-core-test/cutefish");
    EXPECT_EQ(preferencesFile("compositor"), "/tmp/cutefish-core-test/cutefish/compositor.conf");

    setConfigHomeForTesting({});
    EXPECT_EQ(preferencesFile("shell"), base::paths::configHome() + "/cutefish/shell.conf");
    setConfigHomeForTesting(scratch);
}

TEST(ProcessEnvironmentTest, ChildrenGetTheCurrentEnvironment)
{
    setenv("CUTEFISH_CORE_TEST_SET", "outer", 1);
    unsetenv("CUTEFISH_CORE_TEST_UNSET");

    const std::vector<std::string> child = childEnvironment();
    EXPECT_EQ(std::count(child.begin(), child.end(), "CUTEFISH_CORE_TEST_SET=outer"), 1);
    EXPECT_EQ(std::count_if(child.begin(), child.end(), [](const std::string &entry) {
                  return entry.starts_with("CUTEFISH_CORE_TEST_UNSET=");
              }),
              0);
    EXPECT_GT(child.size(), 1u);
}

} // namespace
} // namespace cutefish
