// SPDX-License-Identifier: BSD-3-Clause
// Exercise the installed native phase descriptor, session observer, production
// shared loader and asynchronous image cache. No HEIF decoder runs in the shell.
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <gtest/gtest.h>

#include "base/file.h"
#include "compositor/compositor.h"
#include "core/preferences.h"
#include "fake_renderer.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/wallpaper_node.h"
#include "session/session_controller.h"
#include "shell/wallpaper/wallpaper.h"
#include "temporary_directory.h"
#include "ui/theme.h"
#include "wm/window_manager.h"

using namespace cutefish;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace {
struct RestoreSettings {
    ui::Theme original = ui::Theme::current();
    std::optional<std::string> tz = std::getenv("TZ") ? std::optional<std::string>(std::getenv("TZ")) : std::nullopt;
    ~RestoreSettings() {
        ui::Theme::setCurrent(original);
        if (tz) setenv("TZ",tz->c_str(),1); else unsetenv("TZ");
        tzset();
    }
};

TEST(HeicWallpaper, SharedDesktopAndLockFollowAppearanceLocalClockAndLocation)
{
    test::TemporaryDirectory tmp;
    RestoreSettings guard;
    auto theme = guard.original;
    theme.darkMode = false;
    ui::Theme::setCurrent(theme);
    setenv("TZ","UTC0",1);
    tzset();
    const fs::path images(HEIC_TEST_IMAGES);
    const std::string root = tmp.filePath("managed");
    const std::string services = tmp.filePath("services.conf");
    fs::create_directories(preferencesDirectory()); // redirected by gtest_toolkit_main
    const auto locations = preferencesFile("wallpaper");
    ASSERT_TRUE(base::file::writeAtomically(locations,"[WallpaperSolar]\n"));
    const auto make = [&](char c, const std::string &rules, bool broken = false) {
        const std::string id(64,c), bundle = "managed/"+id+'/';
        EXPECT_TRUE(tmp.write(bundle+".medusa-heic-v1",id+"\n"));
        EXPECT_TRUE(tmp.write(bundle+"asset.tsv","MEDUSA_HEIC\t1\n"
                              "v\t0\tstill-0000.jpg\nv\t1\tstill-0001.jpg\nd\t0\n"+rules));
        fs::copy_file(images/"warm.jpg",tmp.filePath(bundle+"still-0000.jpg"));
        if (broken)
            EXPECT_TRUE(tmp.write(bundle+"still-0001.jpg","not a JPEG"));
        else
            fs::copy_file(images/"cool.jpg",tmp.filePath(bundle+"still-0001.jpg"));
        const auto cover = tmp.filePath(bundle+"cover.jpg");
        fs::copy_file(images/"cover.jpg",cover);
        return cover;
    };
    const auto apr = make('a',"a\tlight\t0\na\tdark\t1\n");
    const auto clock = make('b',"t\t0\t0\nt\t0.5\t1\n");
    const auto solar = make('c',"t\t0\t0\ns\t45\t120\t1\n");
    const auto corrupt = make('d',"a\tlight\t0\na\tdark\t1\n",true);
    const std::string jpg = tmp.filePath("plain.jpg");
    fs::copy_file(images/"warm.jpg",jpg);
    scene::Node surfaces, lock;
    testsupport::FakeRenderer renderer;
    compositor::Compositor compositor(&surfaces);
    input::Seat seat(&compositor);
    wm::WindowManager wm(&compositor,&seat);
    const base::Rect bounds(0,0,256,144);
    wm.setOutputBounds(bounds);
    session::SecureContainer secure(&lock);
    session::SessionController session(&secure);
    {
        shell::Shell shell({&compositor,&wm,&seat,nullptr});
        shell::Wallpaper wallpaper(&shell,tmp.filePath("cache"),services,root);
        wallpaper.followSession(&session);
        session.setOutputs({{"panel",bounds,1.,true,bounds.size()}});
        auto *node = wallpaper.node(shell.outputs().front().name);
        ASSERT_NE(nullptr,node);
        // The real service records only the registered cover, not phase names.
        auto select = [&](const std::string &cover) {
            if (session.isBlocked()) {
                ASSERT_TRUE(session.requestUnlock());
                session.notifyOutputPresented("panel");
            }
            ASSERT_TRUE(base::file::writeAtomically(services,"[Appearance]\nBackgroundType=0\nWallpaper="+cover+"\n"));
            secure.setSettingsFile(services,false);
            shell::Wallpaper::Background bg;
            bg.path=cover;
            wallpaper.setBackground(bg);
            ASSERT_TRUE(session.requestLock());
            secure.finishTransition();
            session.notifyOutputPresented("panel");
            ASSERT_EQ(session.state(),session::SessionState::Locked);
        };
        auto shown = [&](char channel) {
            if (!wallpaper.isReady() || !node->picture() || secure.wallpaperPicture("panel")!=node->picture())
                return false;
            const auto *sharedTexture=node->picture()->texture(renderer);
            if (!sharedTexture)
                return false;
            const auto paints=[&](const scene::Node &surface) {
                renderer.calls.clear();
                surface.render(renderer);
                return std::any_of(renderer.calls.begin(),renderer.calls.end(),
                                   [&](const auto &call){return call.texture==sharedTexture;});
            };
            if (!paints(*node) || !paints(*secure.shieldContainer()))
                return false;
            const auto &strip=node->picture()->barStrip();
            if (strip.isNull()) return false;
            const auto pixel=strip.pixel(0,0);
            const int r=(pixel>>16)&255, g=(pixel>>8)&255, b=pixel&255;
            return channel=='r' ? r>180 && g<80 && b<80 : channel=='g' ? g>150 && r<80 && b<90
                                                                          : b>160 && r<80 && g<80;
        };
        auto wait = [&](char c) { return test::runUntil([&]{return shown(c);},5s); };

        select(apr);
        ASSERT_TRUE(wait('r'));
        theme.darkMode=true; ui::Theme::setCurrent(theme);
        ASSERT_TRUE(wait('b'));
        EXPECT_EQ(session.state(),session::SessionState::Locked);
        EXPECT_EQ(secure.picture(),apr);
        ASSERT_TRUE(fs::remove(fs::path(apr).parent_path()/"still-0001.jpg"));
        ASSERT_TRUE(wait('g')); // inotify: selected phase was deleted
        select(corrupt);
        ASSERT_TRUE(wait('g')); // real JPEG decode failed, fall back to shared cover
        EXPECT_EQ(wallpaper.background().path,corrupt);

        select(clock);
        ASSERT_TRUE(test::runUntil([&]{return shown('r') || shown('b');},5s));
        const char before=shown('r')?'r':'b';
        session.setSleeping(true);
        setenv("TZ","UTC-12",1); // cross a half-day phase without altering system time
        session.setSleeping(false);
        ASSERT_TRUE(wait(before=='r'?'b':'r'));
        EXPECT_EQ(secure.picture(),clock);

        select(solar);
        ASSERT_TRUE(wait('r')); // h24 fallback when no coordinates are configured
        ASSERT_TRUE(base::file::writeAtomically(locations,"[WallpaperSolar]\nLatitude=54.25\nLongitude=68.75\n"));
        ASSERT_TRUE(wait('b')); // offline coordinate change notified by file watch
        ASSERT_TRUE(base::file::writeAtomically(locations,"[WallpaperSolar]\n"));
        ASSERT_TRUE(wait('r'));
        select(jpg);
        ASSERT_TRUE(wait('r'));
        theme.darkMode=false; ui::Theme::setCurrent(theme);
        EXPECT_EQ(wallpaper.background().path,jpg);
        EXPECT_EQ(secure.picture(),jpg);
        EXPECT_TRUE(shown('r'));
    }
    seat.shutdown();
}
} // namespace
