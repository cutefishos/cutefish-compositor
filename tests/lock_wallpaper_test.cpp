// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "base/file.h"
#include "compositor/output_scale.h"
#include "display/display_types.h"
#include "fake_renderer.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "scene/wallpaper_picture.h"
#include "session/secure_container.h"
#include "session/session_controller.h"
#include "ui/bitmap.h"

using namespace cutefish;
using session::SessionState;

namespace {

const base::Rect kOutput(0, 0, 1000, 800);
const std::string kOutputName = "DP-1";

std::shared_ptr<scene::WallpaperPicture> makePicture(uint32_t argb)
{
    ui::Bitmap image(kOutput.size(), ui::Bitmap::Format::Argb32Premultiplied);
    image.fill(argb);
    ui::Bitmap barStrip(256, 10, ui::Bitmap::Format::Argb32Premultiplied);
    barStrip.fill(argb);
    return std::make_shared<scene::WallpaperPicture>(image, barStrip, 10);
}

class LockWallpaperTest : public testing::Test
{
protected:
    void SetUp() override
    {
        scene.setSize(kOutput.size());
        secure.setPictureLoader([this](const std::string &path, const base::Size &, const base::Size &deviceSize,
                                       std::function<void(const std::shared_ptr<scene::WallpaperPicture> &)> done) {
            asked = deviceSize;
            const auto shown = desktop.find(path);
            done(shown != desktop.end() ? shown->second : nullptr);
            return std::shared_ptr<void>();
        });
        secure.setOutputs({{kOutputName, kOutput}});
        for (const char *name : {"/a.jpg", "/b.jpg"})
            ASSERT_TRUE(base::file::writeAtomically(directory.path() + name, "picture"));
    }

    std::string picturePath(const char *name) const { return directory.path() + name; }

    void showOnDesktop(const char *name, uint32_t argb)
    {
        desktop[picturePath(name)] = makePicture(argb);
        ASSERT_NE(nullptr, desktop[picturePath(name)]->texture(renderer));
        ASSERT_TRUE(base::file::writeAtomically(settings, "[Appearance]\nBackgroundType=0\nWallpaper="
                                                                  + picturePath(name) + "\n"));
    }

    std::vector<const render::Texture *> drawLock()
    {
        renderer.calls.clear();
        secureNode->render(renderer);
        std::vector<const render::Texture *> textures;
        for (const auto &call : renderer.calls) {
            if (call.texture)
                textures.push_back(call.texture);
        }
        return textures;
    }

    void lockFully()
    {
        ASSERT_TRUE(controller.requestLock());
        controller.notifyFramePresented();
        ASSERT_EQ(SessionState::Locked, controller.state());
    }

    void unlock()
    {
        ASSERT_TRUE(controller.requestUnlock());
        controller.notifyFramePresented();
        ASSERT_EQ(SessionState::Active, controller.state());
    }

    base::file::TemporaryDirectory directory {"/tmp", "lock-wallpaper-test"};
    const std::string settings = directory.path() + "/services.conf";
    scene::Scene scene;
    scene::Node *secureNode = scene.root()->addChild(std::make_unique<scene::Node>("secure"));
    testsupport::FakeRenderer renderer;
    session::SecureContainer secure {secureNode};
    session::SessionController controller {&secure, nullptr};
    std::map<std::string, std::shared_ptr<scene::WallpaperPicture>> desktop;
    base::Size asked;
};

} // namespace

TEST_F(LockWallpaperTest, TheLockDrawsTheDesktopsTextureWithoutACopy)
{
    showOnDesktop("/a.jpg", 0xff336699u);
    secure.setSettingsFile(settings, false);
    ASSERT_TRUE(secure.isWallpaperReady());
    const int textures = testsupport::FakeTexture::alive;

    lockFully();
    const render::Texture *shared = desktop[picturePath("/a.jpg")]->texture(renderer);
    const std::vector<const render::Texture *> drawn = drawLock();
    EXPECT_NE(std::find(drawn.begin(), drawn.end(), shared), drawn.end());
    EXPECT_EQ(textures, testsupport::FakeTexture::alive);
    EXPECT_TRUE(desktop[picturePath("/a.jpg")]->image().isNull());
    EXPECT_EQ(desktop[picturePath("/a.jpg")], secure.wallpaperPicture(kOutputName));
    EXPECT_TRUE(secure.wallpaperImage(kOutputName).isNull());

    unlock();
    EXPECT_EQ(shared, desktop[picturePath("/a.jpg")]->texture(renderer));
    lockFully();
    const std::vector<const render::Texture *> again = drawLock();
    EXPECT_NE(std::find(again.begin(), again.end(), shared), again.end());
}

TEST_F(LockWallpaperTest, APictureReplacedWhileLockedStaysUpUntilUnlocked)
{
    showOnDesktop("/a.jpg", 0xff336699u);
    secure.setSettingsFile(settings, false);
    lockFully();
    const std::weak_ptr<scene::WallpaperPicture> old = desktop[picturePath("/a.jpg")];
    const render::Texture *oldTexture = old.lock()->texture(renderer);

    showOnDesktop("/b.jpg", 0xff996633u);
    desktop.erase(picturePath("/a.jpg"));
    ASSERT_FALSE(old.expired());
    const std::vector<const render::Texture *> drawn = drawLock();
    EXPECT_NE(std::find(drawn.begin(), drawn.end(), oldTexture), drawn.end());

    unlock();
    EXPECT_TRUE(old.expired());
    EXPECT_EQ(desktop[picturePath("/b.jpg")], secure.wallpaperPicture(kOutputName));
}

TEST_F(LockWallpaperTest, ItAsksForTheOutputsPixelsAtAFractionalScale)
{
    showOnDesktop("/a.jpg", 0xff336699u);
    secure.setSettingsFile(settings, false);
    secure.setOutputs({{kOutputName, base::Rect(0, 0, 1235, 823), 1.75, true, base::Size(2160, 1440)}});
    EXPECT_EQ(base::Size(2160, 1440), asked);
    secure.setOutputs({{kOutputName, base::Rect(0, 0, 1235, 823), 1.75, true}});
    EXPECT_EQ(base::Size(2161, 1440), asked);
}

TEST_F(LockWallpaperTest, AMirrorsShieldsAllAskForTheFirstDestinationsPixels)
{
    const auto physical = [](const char *name, const base::Size &pixels) {
        display::DisplaySnapshot snapshot;
        snapshot.sessionId = display::DisplayId(name);
        snapshot.currentMode = display::DisplayMode {pixels};
        return snapshot;
    };
    display::LogicalDisplay logical;
    logical.id = display::DisplayId("panel");
    logical.destinations = {display::DisplayId("panel"), display::DisplayId("projector")};
    logical.waylandName = kOutputName;
    logical.bounds = base::Rect(0, 0, 1235, 823);
    logical.scale = *compositor::OutputScale::fromNumerator(210);
    logical.primary = true;
    display::AppliedConfiguration applied;
    applied.physicalDisplays = {physical("panel", {2160, 1440}), physical("projector", {1920, 1080})};
    applied.logicalDisplays = {logical};
    controller.setDisplayConfiguration(applied);
    ASSERT_EQ(2u, secure.outputs().size());
    for (const session::SecureOutput &output : secure.outputs())
        EXPECT_EQ(base::Size(2160, 1440), output.pixelSize) << output.name;
}
