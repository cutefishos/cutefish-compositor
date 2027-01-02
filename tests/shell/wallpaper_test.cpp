// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <linux/input-event-codes.h>
#include <gtest/gtest.h>

#include "base/thread_pool.h"
#include "compositor/capture_source.h"
#include "compositor/compositor.h"
#include "compositor/output_scale.h"
#include "compositor/surface.h"
#include "display/display_manager.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "render/renderer.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "scene/wallpaper_node.h"
#include "scene/window_animation.h"
#include "shell/shell.h"
#include "shell/shell_window.h"
#include "ui/embedded_window.h"
#include "ui/view.h"
#include "shell/wallpaper/bar_backdrop.h"
#include "shell/wallpaper/wallpaper.h"
#include "shell/wallpaper/wallpaper_cache.h"
#include "shm_test_util.h"
#include "temporary_directory.h"
#include "ui/bitmap.h"
#include "ui/theme.h"
#include "wm/window.h"
#include "wm/window_manager.h"

using namespace cutefish;

namespace {

const base::Rect kOutput(0, 0, 1440, 960);
const base::Size kDevice(2160, 1440);

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

std::string writePicture(const test::TemporaryDirectory &directory, const std::string &name, int width, int height,
                         uint32_t argb)
{
    ui::Bitmap image(width, height, ui::Bitmap::Format::Argb32Premultiplied);
    image.fill(argb);
    const std::string path = directory.filePath(name);
    EXPECT_TRUE(image.savePng(path));
    return path;
}

std::vector<std::string> filesIn(const std::string &directory)
{
    std::vector<std::string> files;
    if (DIR *dir = opendir(directory.c_str())) {
        while (const dirent *entry = readdir(dir)) {
            if (entry->d_name[0] != '.')
                files.push_back(directory + '/' + entry->d_name);
        }
        closedir(dir);
    }
    return files;
}

ui::Bitmap loadNow(shell::WallpaperCache &cache, const std::string &path, const base::Size &size)
{
    ui::Bitmap result;
    bool done = false;
    const std::shared_ptr<void> request = cache.load(path, size, [&](const ui::Bitmap &image) {
        result = image;
        done = true;
    });
    EXPECT_TRUE(test::runUntil([&] { return done; }, std::chrono::seconds(10)));
    return result;
}

} // namespace

TEST(WallpaperCacheTest, CropsTheMiddleOfWhatCoversTheScreen)
{
    test::TemporaryDirectory directory;
    // Red, green and blue thirds, the green one in the middle.
    ui::Bitmap image(300, 100, ui::Bitmap::Format::Argb32Premultiplied);
    for (int y = 0; y < 100; ++y) {
        for (int x = 0; x < 300; ++x)
            image.setPixel(x, y, x < 100 ? 0xffff0000u : x < 200 ? 0xff00ff00u : 0xff0000ffu);
    }
    const std::string path = directory.filePath("thirds.png");
    ASSERT_TRUE(image.savePng(path));

    // A square screen sees the middle third, scaled to cover it.
    const ui::Bitmap square = shell::WallpaperCache::decode(path, {60, 60});
    ASSERT_EQ(base::Size(60, 60), square.size());
    EXPECT_EQ(0xff00ff00u, square.pixel(1, 1));
    EXPECT_EQ(0xff00ff00u, square.pixel(58, 58));
    const ui::Bitmap wide = shell::WallpaperCache::decode(path, {150, 50});
    ASSERT_EQ(base::Size(150, 50), wide.size());
    EXPECT_EQ(0xffff0000u, wide.pixel(2, 25));
    EXPECT_EQ(0xff0000ffu, wide.pixel(147, 25));
    EXPECT_EQ(ui::Bitmap::Format::Argb32Premultiplied, wide.format());

    EXPECT_TRUE(shell::WallpaperCache::decode(directory.filePath("missing.png"), {60, 60}).isNull());
}

TEST(WallpaperCacheTest, APictureKeepsTheStripItsBarIsJudgedFrom)
{
    test::TemporaryDirectory directory;
    const base::Size device(1080, 720);
    const int barRows = 48;
    ui::Bitmap image(512, 384, ui::Bitmap::Format::Argb32Premultiplied);
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            // Grain a few pixels across, as in leaves or rock, over a sky.
            uint32_t hash = uint32_t(x / 3) * 2654435761u ^ uint32_t(y / 3) * 2246822519u;
            hash ^= hash >> 15;
            const uint32_t level = y < 40 ? 0x80 + (hash & 0x3f) : 0x30 + (hash & 0x7f);
            image.setPixel(x, y, 0xff000000u | level << 16 | (level + 0x20) << 8 | level / 2);
        }
    }
    const std::string path = directory.filePath("grain.png");
    ASSERT_TRUE(image.savePng(path));

    shell::WallpaperCache cache(directory.filePath("cache"));
    std::shared_ptr<scene::WallpaperPicture> picture;
    const std::shared_ptr<void> request = cache.loadPicture(
            path, device, barRows, [&](const std::shared_ptr<scene::WallpaperPicture> &loaded) { picture = loaded; });
    ASSERT_TRUE(test::runUntil([&] { return picture != nullptr; }, std::chrono::seconds(10)));
    const shell::BarBackdrop::Sample whole =
            shell::BarBackdrop::sampleImage(shell::WallpaperCache::decode(path, device), barRows);
    const shell::BarBackdrop::Sample kept = shell::BarBackdrop::sampleStrip(picture->barStrip());
    ASSERT_TRUE(kept.valid);
    EXPECT_DOUBLE_EQ(whole.red, kept.red);
    EXPECT_DOUBLE_EQ(whole.green, kept.green);
    EXPECT_DOUBLE_EQ(whole.blue, kept.blue);
    EXPECT_DOUBLE_EQ(whole.detail, kept.detail);
    EXPECT_LE(picture->barStrip().sizeInBytes(), size_t(16 * 1024));
    ASSERT_FALSE(picture->thumbnail().isNull());
    EXPECT_EQ(base::Size(64, 43), picture->thumbnail().size());
    EXPECT_EQ(ui::Bitmap::Format::Argb32Premultiplied, picture->thumbnail().format());
    EXPECT_LE(picture->thumbnail().sizeInBytes(), size_t(16 * 1024));

    testsupport::FakeRenderer renderer;
    ASSERT_NE(nullptr, picture->texture(renderer));
    EXPECT_TRUE(picture->image().isNull());
    EXPECT_FALSE(picture->thumbnail().isNull());
}

TEST(WallpaperCacheTest, SharesOneDecodeAndKeepsItForTheNextSession)
{
    test::TemporaryDirectory directory;
    const std::string cacheDirectory = directory.filePath("cache");
    const std::string path = writePicture(directory, "grey.png", 64, 48, 0xff808080u);
    {
        shell::WallpaperCache cache(cacheDirectory);
        ui::Bitmap first;
        ui::Bitmap second;
        const std::shared_ptr<void> a = cache.load(path, {32, 24}, [&](const ui::Bitmap &image) { first = image; });
        const std::shared_ptr<void> b = cache.load(path, {32, 24}, [&](const ui::Bitmap &image) { second = image; });
        ASSERT_TRUE(test::runUntil([&] { return !first.isNull() && !second.isNull(); }));
        EXPECT_EQ(first.constBits(), second.constBits());
        ui::Bitmap third;
        const std::shared_ptr<void> c = cache.load(path, {32, 24}, [&](const ui::Bitmap &image) { third = image; });
        EXPECT_EQ(first.constBits(), third.constBits());
        EXPECT_EQ(first.constBits(), cache.cached(path, {32, 24})->image().constBits());
        bool heard = false;
        std::shared_ptr<void> dropped = cache.load(path, {16, 12}, [&](const ui::Bitmap &) { heard = true; });
        dropped.reset();
        ASSERT_TRUE(test::runUntil([&] { return cache.cached(path, {16, 12}) != nullptr; }));
        EXPECT_FALSE(heard);
    }
    ASSERT_TRUE(test::runUntil([&] { return filesIn(cacheDirectory).size() == 2; }));

    // The next session reads the file: its last pixel, changed on disk, is
    // what it gets.
    const std::string key = shell::WallpaperCache::cacheKey(path, {32, 24});
    ASSERT_FALSE(key.empty());
    std::string cacheFile;
    for (const std::string &file : filesIn(cacheDirectory)) {
        struct stat info;
        stat(file.c_str(), &info);
        if (info.st_size > 32 * 24 * 4 && info.st_size < 16 * 12 * 4 * 8)
            cacheFile = file;
    }
    ASSERT_FALSE(cacheFile.empty());
    const int fd = open(cacheFile.c_str(), O_WRONLY);
    ASSERT_GE(fd, 0);
    const uint32_t marker = 0xff123456u;
    ASSERT_EQ(ssize_t(sizeof(marker)), pwrite(fd, &marker, sizeof(marker), lseek(fd, 0, SEEK_END) - 4));
    close(fd);
    shell::WallpaperCache next(cacheDirectory);
    EXPECT_EQ(marker, loadNow(next, path, {32, 24}).pixel(31, 23));

    writePicture(directory, "grey.png", 64, 48, 0xff202020u);
    shell::WallpaperCache edited(cacheDirectory);
    EXPECT_EQ(0xff202020u, loadNow(edited, path, {32, 24}).pixel(31, 23));
}

namespace cutefish::shell {

class WallpaperCacheTestAccess
{
public:
    static void setExpiryDelay(WallpaperCache &cache, std::chrono::milliseconds delay)
    {
        cache.m_expiryDelay = delay;
    }
};

} // namespace cutefish::shell

namespace {

// Decodes no screen shows go after `delay`; on show until then, so the delay counts
// from the end of this.
struct ExpiringCache {
    ExpiringCache(test::TemporaryDirectory &directory, std::chrono::milliseconds delay)
        : cacheDirectory(directory.filePath("cache"))
        , cache(cacheDirectory)
        , path(writePicture(directory, "grey.png", 64, 48, 0xff808080u))
    {
        shell::WallpaperCacheTestAccess::setExpiryDelay(cache, delay);
        cache.setShown({{path, size}});
        first = loadNow(cache, path, size);
        EXPECT_TRUE(test::runUntil([&] { return filesIn(cacheDirectory).size() == 1; }));
        cache.setShown({});
    }

    std::string cacheDirectory;
    shell::WallpaperCache cache;
    std::string path;
    const base::Size size {32, 24};
    ui::Bitmap first;
};

} // namespace

TEST(WallpaperCacheTest, APictureNoScreenShowsLeavesMemoryAfterTheDelay)
{
    test::TemporaryDirectory directory;
    ExpiringCache expiring(directory, std::chrono::milliseconds(50));
    ASSERT_NE(nullptr, expiring.cache.cached(expiring.path, expiring.size));
    EXPECT_TRUE(test::runUntil([&] { return !expiring.cache.cached(expiring.path, expiring.size); }));
}

TEST(WallpaperCacheTest, APictureOnShowStays)
{
    test::TemporaryDirectory directory;
    ExpiringCache expiring(directory, std::chrono::milliseconds(50));
    expiring.cache.setShown({{expiring.path, expiring.size}});
    const std::string other = writePicture(directory, "dark.png", 64, 48, 0xff202020u);
    ASSERT_FALSE(loadNow(expiring.cache, other, expiring.size).isNull());
    EXPECT_TRUE(test::runUntil([&] { return !expiring.cache.cached(other, expiring.size); }));
    test::runFor(std::chrono::milliseconds(150));
    EXPECT_EQ(expiring.cache.cached(expiring.path, expiring.size)->image().constBits(), expiring.first.constBits());
    expiring.cache.setShown({});
    EXPECT_TRUE(test::runUntil([&] { return !expiring.cache.cached(expiring.path, expiring.size); }));
}

TEST(WallpaperCacheTest, APictureThatLeftMemoryComesBackFromTheDiskCache)
{
    test::TemporaryDirectory directory;
    ExpiringCache expiring(directory, std::chrono::milliseconds(50));
    const ui::Bitmap first = expiring.first.copy(expiring.first.rect());
    ASSERT_TRUE(test::runUntil([&] { return !expiring.cache.cached(expiring.path, expiring.size); }));
    const std::string cacheFile = filesIn(expiring.cacheDirectory).front();
    const int fd = open(cacheFile.c_str(), O_WRONLY);
    ASSERT_GE(fd, 0);
    const uint32_t marker = 0xff123456u;
    ASSERT_EQ(ssize_t(sizeof(marker)), pwrite(fd, &marker, sizeof(marker), lseek(fd, 0, SEEK_END) - 4));
    close(fd);
    bool atOnce = false;
    ui::Bitmap again;
    const std::shared_ptr<void> request =
            expiring.cache.load(expiring.path, expiring.size, [&](const ui::Bitmap &image) { again = image; });
    atOnce = !again.isNull();
    ASSERT_TRUE(test::runUntil([&] { return !again.isNull(); }));
    EXPECT_FALSE(atOnce);
    EXPECT_EQ(marker, again.pixel(31, 23));
    for (int y = 0; y < expiring.size.height(); ++y) {
        for (int x = 0; x < expiring.size.width(); ++x) {
            if (x != 31 || y != 23)
                ASSERT_EQ(first.pixel(x, y), again.pixel(x, y)) << x << "," << y;
        }
    }
}

TEST(WallpaperCacheTest, ARequestDuringTheDelayStartsItAgain)
{
    test::TemporaryDirectory directory;
    ExpiringCache expiring(directory, std::chrono::milliseconds(1000));
    test::runFor(std::chrono::milliseconds(600));
    ui::Bitmap again;
    const std::shared_ptr<void> request =
            expiring.cache.load(expiring.path, expiring.size, [&](const ui::Bitmap &image) { again = image; });
    EXPECT_EQ(again.constBits(), expiring.first.constBits());
    test::runFor(std::chrono::milliseconds(600));
    EXPECT_NE(nullptr, expiring.cache.cached(expiring.path, expiring.size));
    EXPECT_TRUE(test::runUntil([&] { return !expiring.cache.cached(expiring.path, expiring.size); }));
}

TEST(WallpaperCacheTest, ThreeShownSizesShareTheirUploadedPicturesAndOnlyOldSizesAreEvicted)
{
    test::TemporaryDirectory directory;
    shell::WallpaperCache cache(directory.filePath("cache"));
    const std::string path = writePicture(directory, "grey.png", 64, 48, 0xff808080u);
    cache.setShown({{path, {32, 24}}, {path, {40, 30}}, {path, {48, 36}}});
    testsupport::FakeRenderer renderer;
    std::vector<std::shared_ptr<scene::WallpaperPicture>> pictures;
    for (int width : {32, 40, 48}) {
        const size_t previous = pictures.size();
        const auto request = cache.loadPicture(path, {width, width * 3 / 4}, 2,
                                               [&](const auto &picture) { pictures.push_back(picture); });
        ASSERT_TRUE(test::runUntil([&] { return pictures.size() > previous; }));
        ASSERT_TRUE(pictures.back());
        ASSERT_TRUE(pictures.back()->texture(renderer));
    }
    ASSERT_FALSE(loadNow(cache, path, {16, 12}).isNull());
    ASSERT_FALSE(loadNow(cache, path, {24, 18}).isNull());
    EXPECT_FALSE(cache.cached(path, {16, 12}));
    EXPECT_EQ(cache.cached(path, {32, 24}), pictures[0]);
    EXPECT_EQ(cache.cached(path, {40, 30}), pictures[1]);
    EXPECT_EQ(cache.cached(path, {48, 36}), pictures[2]);
    cache.setShown({{path, {48, 36}}});
    EXPECT_FALSE(cache.cached(path, {32, 24}));
    EXPECT_FALSE(cache.cached(path, {40, 30}));
    EXPECT_EQ(cache.cached(path, {48, 36}), pictures[2]);
}

TEST(WallpaperCacheTest, AnUploadedPictureHoldsNoDecodeAndPixelsAreDecodedAgain)
{
    test::TemporaryDirectory directory;
    shell::WallpaperCache cache(directory.filePath("cache"));
    const std::string path = writePicture(directory, "grey.png", 64, 48, 0xff808080u);
    std::shared_ptr<scene::WallpaperPicture> picture;
    const std::shared_ptr<void> request = cache.loadPicture(
            path, {32, 24}, 2, [&](const std::shared_ptr<scene::WallpaperPicture> &loaded) { picture = loaded; });
    ASSERT_TRUE(test::runUntil([&] { return picture != nullptr; }));
    EXPECT_EQ(1, cache.memory().first);
    EXPECT_EQ(0xff808080u, picture->barStrip().pixel(1, 1));

    testsupport::FakeRenderer renderer;
    ASSERT_NE(nullptr, picture->texture(renderer));
    EXPECT_TRUE(picture->image().isNull());
    EXPECT_EQ(0, cache.memory().first);
    EXPECT_EQ(0u, cache.memory().second);

    EXPECT_EQ(0xff808080u, loadNow(cache, path, {32, 24}).pixel(1, 1));
    EXPECT_EQ(picture, cache.cached(path, {32, 24}));
    EXPECT_EQ(0, cache.memory().first);
}

TEST(WallpaperCacheTest, APictureAskedForAfterItsPixelsGetsItsStrip)
{
    test::TemporaryDirectory directory;
    shell::WallpaperCache cache(directory.filePath("cache"));
    const std::string path = writePicture(directory, "grey.png", 64, 48, 0xff808080u);
    const auto loadPicture = [&](const base::Size &size) {
        std::shared_ptr<scene::WallpaperPicture> picture;
        const std::shared_ptr<void> request = cache.loadPicture(
                path, size, 2, [&](const std::shared_ptr<scene::WallpaperPicture> &loaded) { picture = loaded; });
        EXPECT_TRUE(test::runUntil([&] { return picture != nullptr; }));
        return picture;
    };

    ASSERT_FALSE(loadNow(cache, path, {32, 24}).isNull());
    const std::shared_ptr<scene::WallpaperPicture> after = loadPicture({32, 24});
    ASSERT_NE(nullptr, after);
    EXPECT_EQ(0xff808080u, after->barStrip().pixel(1, 1));
    ASSERT_FALSE(after->thumbnail().isNull());
    EXPECT_EQ(0xff808080u, after->thumbnail().pixel(1, 1));

    ui::Bitmap pixels;
    const std::shared_ptr<void> first =
            cache.load(path, {16, 12}, [&](const ui::Bitmap &image) { pixels = image; });
    const std::shared_ptr<scene::WallpaperPicture> joined = loadPicture({16, 12});
    ASSERT_NE(nullptr, joined);
    EXPECT_FALSE(pixels.isNull());
    EXPECT_EQ(0xff808080u, joined->barStrip().pixel(1, 1));
}

TEST(WallpaperCacheTest, KeepsTheLastFourFiles)
{
    test::TemporaryDirectory directory;
    const std::string cacheDirectory = directory.filePath("cache");
    shell::WallpaperCache cache(cacheDirectory);
    for (int i = 0; i < 6; ++i) {
        const std::string path = writePicture(directory, "p" + std::to_string(i) + ".png", 20, 20, 0xff000000u + i);
        ASSERT_FALSE(loadNow(cache, path, {10, 10}).isNull());
        // Each written before the next, so their ages differ.
        ASSERT_TRUE(test::runUntil([&] { return filesIn(cacheDirectory).size() == size_t(std::min(i + 1, 4)); }));
        usleep(10000);
    }
    EXPECT_EQ(size_t(shell::WallpaperCache::kMaxCachedFiles), filesIn(cacheDirectory).size());
    EXPECT_TRUE(loadNow(cache, directory.filePath("missing.png"), {10, 10}).isNull());
}

namespace {

class WallpaperTest : public testing::Test
{
protected:
    scene::Scene scene;
    scene::Node *surfaceContainer = scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    scene::Node *earlier = surfaceContainer->addChild(std::make_unique<scene::Node>("earlier"));
    compositor::Compositor compositor {surfaceContainer};
    testsupport::FakeRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager manager {&compositor, &seat};
    test::TemporaryDirectory directory;
    std::unique_ptr<shell::Shell> shell;
    shell::Wallpaper *wallpaper = nullptr;
    std::vector<std::unique_ptr<compositor::Surface>> surfaces;
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(1 << 22);

    void SetUp() override
    {
        scene.setSize(kOutput.size());
        compositor.setOutputScale(*compositor::OutputScale::fromNumerator(180));
        manager.setOutputBounds(kOutput);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
        shell = std::make_unique<shell::Shell>(shell::ShellEnvironment {&compositor, &manager, &seat, nullptr});
        wallpaper = shell->addComponent(
                std::make_unique<shell::Wallpaper>(shell.get(), directory.filePath("cache")));
    }

    void TearDown() override
    {
        shell.reset();
        seat.shutdown();
    }

    scene::WallpaperNode *node() const { return wallpaper->node({}); }

    void showPicture(const std::string &path)
    {
        shell::Wallpaper::Background background;
        background.path = path;
        wallpaper->setBackground(background);
    }

    wm::Window *openApplication(const base::Rect &bounds)
    {
        surfaces.push_back(compositor.createSurface());
        compositor::Surface *surface = surfaces.back().get();
        surface->attach(pool->createBuffer(bounds.size(), 0, bounds.width() * 4, render::PixelFormat::Bgrx8888,
                                           nullptr),
                        {});
        surface->commit();
        compositor.updateTextures(renderer);
        wm::Window *window = manager.createWindow(surface, {.requestedSize = bounds.size(), .applicationId = "app"});
        window->setBounds(bounds);
        window->activate();
        return window;
    }
};

} // namespace

TEST_F(WallpaperTest, EachOutputHasANodeUnderEverythingElse)
{
    ASSERT_NE(nullptr, node());
    EXPECT_EQ(node(), surfaceContainer->children().front());
    EXPECT_EQ(kOutput, node()->geometry());
    EXPECT_EQ(scene::Node::Content::Opaque, node()->content());
    EXPECT_FALSE(wallpaper->isReady());
    EXPECT_EQ(0.0f, node()->color().r);

    openApplication(base::Rect(100, 100, 300, 200));
    EXPECT_EQ(node(), surfaceContainer->children().front());

    showPicture(writePicture(directory, "dark.png", 64, 64, 0xff202020u));
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady(); }, std::chrono::seconds(10)));
    ASSERT_NE(nullptr, node()->picture());
    EXPECT_EQ(kDevice, node()->picture()->size());
}

TEST_F(WallpaperTest, ANewPictureReplacesTheOldOnceDecodedAndJudged)
{
    showPicture(writePicture(directory, "dark.png", 64, 64, 0xff202020u));
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isJudged(); }, std::chrono::seconds(10)));
    EXPECT_TRUE(wallpaper->style().useLightForeground);
    EXPECT_FALSE(wallpaper->style().gradientVisible);
    EXPECT_FALSE(node()->gradient());
    const scene::WallpaperPicture *dark = node()->picture().get();

    const scene::WallpaperPicture *shownAtVerdict = nullptr;
    base::Subscription verdicts = wallpaper->judgementChanged.connect([&] {
        shownAtVerdict = node()->picture().get();
    });
    showPicture(writePicture(directory, "mid.png", 64, 64, 0xffaaaaaau));
    EXPECT_EQ(dark, node()->picture().get());
    EXPECT_TRUE(wallpaper->style().useLightForeground);
    EXPECT_FALSE(wallpaper->isReady());
    ASSERT_TRUE(test::runUntil([&] { return !wallpaper->style().useLightForeground; }, std::chrono::seconds(10)));
    EXPECT_NE(dark, node()->picture().get());
    EXPECT_EQ(node()->picture().get(), shownAtVerdict);
    EXPECT_EQ(0xffaaaaaau, node()->picture()->barStrip().pixel(1, 1));
    ASSERT_TRUE(node()->gradient());
    EXPECT_EQ((ui::Color {255, 255, 255, 115}), node()->gradient()->color);
    EXPECT_EQ(shell::BarBackdrop::kGradientHeight, node()->gradient()->height);
    EXPECT_EQ(ui::Color::rgb(0xAAAAAA), wallpaper->style().meanColor);
    wallpaper->setGradientSuppressed(true);
    EXPECT_FALSE(node()->gradient());
    wallpaper->setGradientSuppressed(false);
    EXPECT_TRUE(node()->gradient());
    EXPECT_TRUE(wallpaper->isReady());
    render::setOpaqueBackdrop(render::Color {0.9f, 0.9f, 0.9f, 1});
    ui::Theme::setCurrent(ui::Theme::current());
    EXPECT_FALSE(node()->gradient());
    render::setOpaqueBackdrop(std::nullopt);
    ui::Theme::setCurrent(ui::Theme::current());
    EXPECT_TRUE(node()->gradient());
}

TEST_F(WallpaperTest, AnUnreadablePictureKeepsWhatIsUp)
{
    showPicture(writePicture(directory, "dark.png", 64, 64, 0xff202020u));
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady(); }, std::chrono::seconds(10)));
    const scene::WallpaperPicture *dark = node()->picture().get();
    const shell::BarBackdrop::Style style = wallpaper->style();

    showPicture(directory.filePath("missing.jpg"));
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady(); }, std::chrono::seconds(10)));
    EXPECT_EQ(dark, node()->picture().get());
    EXPECT_EQ(style, wallpaper->style());
}

TEST_F(WallpaperTest, WithNothingUpAnUnreadablePictureShowsTheColour)
{
    shell::Wallpaper::Background background;
    background.path = directory.filePath("missing.jpg");
    background.color = ui::Color::rgb(0x336699);
    wallpaper->setBackground(background);
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady(); }, std::chrono::seconds(10)));
    EXPECT_EQ(nullptr, node()->picture());
    EXPECT_FLOAT_EQ(0x33 / 255.0f, node()->color().r);
    EXPECT_FLOAT_EQ(0x99 / 255.0f, node()->color().b);
}

TEST_F(WallpaperTest, AFractionalScaleShowsOnePictureAtTheModesPixels)
{
    const base::Size pixels(2160, 1440);
    const display::DisplayId id("edp");
    display::DisplaySnapshot physical;
    physical.sessionId = id;
    physical.persistentKey = "edid-edp";
    physical.portKey = "port-edp";
    physical.connectorName = "eDP-1";
    physical.devicePath = "/dev/dri/card0";
    physical.physicalSizeMm = {300, 200};
    physical.modes = {{pixels, 60000, 148500, pixels.width() + 100, pixels.height() + 50, 0, "mode", true}};
    physical.currentMode = physical.modes.front();
    display::DisplayManager displays;
    struct Detach {
        wm::WindowManager &manager;
        ~Detach() { manager.setDisplayManager(nullptr); }
    } detach {manager};
    ASSERT_TRUE(displays.installHardware({"instance", "seat0", 1, {physical}}));
    uint64_t revision = 0;
    const auto apply = [&](const base::Rect &bounds, uint32_t scale) {
        const display::LogicalDisplay logical {id,     {id}, "eDP-1", bounds, bounds,
                                               *compositor::OutputScale::fromNumerator(scale),
                                               display::DisplayRotation::Normal, true};
        return displays.installApplied({"instance", 1, ++revision, {physical}, {logical}, {}});
    };

    // At login the display is applied at 1 before the saved 1.75, whose 1235
    // logical columns times 1.75 round to 2161.
    ASSERT_TRUE(apply(base::Rect(0, 0, 2160, 1440), 120));
    manager.setDisplayManager(&displays);
    const std::string path = writePicture(directory, "grain.png", 64, 64, 0xff606060u);
    showPicture(path);
    ASSERT_TRUE(apply(base::Rect(0, 0, 1235, 823), 210));
    ASSERT_EQ(1u, shell->outputs().size());
    EXPECT_EQ(pixels, shell->outputs().front().pixelSize);

    scene::WallpaperNode *node = wallpaper->node("eDP-1");
    ASSERT_NE(nullptr, node);
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady() && wallpaper->isJudged(); },
                               std::chrono::seconds(10)));
    ASSERT_NE(nullptr, node->picture());
    EXPECT_EQ(pixels, node->picture()->size());
    EXPECT_EQ(56, node->picture()->barRows());
    EXPECT_EQ(node->picture(), wallpaper->cache().cached(path, pixels));
    EXPECT_EQ(nullptr, wallpaper->cache().cached(path, {2161, 1440}));

    // A scale change at the same pixels judges the bar again from a strip of its new height.
    ASSERT_TRUE(apply(base::Rect(0, 0, 1440, 960), 180));
    ASSERT_TRUE(test::runUntil([&] { return node->picture()->barRows() == 48; }, std::chrono::seconds(10)));
    EXPECT_EQ(node->picture(), wallpaper->cache().cached(path, pixels));
}

TEST_F(WallpaperTest, AColourOrNothing)
{
    showPicture(writePicture(directory, "dark.png", 64, 64, 0xff202020u));
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady(); }, std::chrono::seconds(10)));

    shell::Wallpaper::Background background;
    background.type = 1;
    background.color = ui::Color::rgb(0xaaaaaa);
    wallpaper->setBackground(background);
    EXPECT_TRUE(wallpaper->isReady());
    EXPECT_EQ(nullptr, node()->picture());
    EXPECT_FLOAT_EQ(0xaa / 255.0f, node()->color().g);
    EXPECT_TRUE(wallpaper->isJudged());
    EXPECT_FALSE(wallpaper->style().useLightForeground);
    ASSERT_TRUE(node()->gradient());
}

TEST_F(WallpaperTest, APressOnTheBareOutputDeactivates)
{
    wm::Window *application = openApplication(base::Rect(100, 100, 300, 200));
    ASSERT_TRUE(application->isActive());
    input.onPointerMotionAbsolute(at(10), {1000, 800});
    input.onPointerButton(at(11), BTN_LEFT, true);
    input.onPointerButton(at(12), BTN_LEFT, false);
    EXPECT_FALSE(application->isActive());
    EXPECT_EQ(nullptr, manager.activation()->activeWindow());
}

TEST_F(WallpaperTest, CaptureTakesTheWallpaperWithTheDesktopOverIt)
{
    showPicture(writePicture(directory, "dark.png", 64, 64, 0xff202020u));
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady(); }, std::chrono::seconds(10)));
    shell::ShellWindow icons(shell.get(), wm::WindowRole::Desktop);
    icons.setContentView(std::make_unique<ui::View>());
    icons.window()->setBackgroundColor(ui::Color {0, 0, 0, 0});
    icons.setGeometry(kOutput);
    icons.show();
    compositor.updateTextures(renderer);
    wm::Window *desktop = icons.wmWindow();
    ASSERT_NE(nullptr, desktop);
    if (auto *animation = dynamic_cast<scene::WindowAnimation *>(desktop->node()))
        animation->finish();

    const std::shared_ptr<compositor::CaptureSource> source = wallpaper->desktopCaptureSource(desktop, {});
    ASSERT_TRUE(source);
    EXPECT_EQ(compositor::CaptureSource::Kind::Window, source->kind);
    EXPECT_EQ(kOutput, source->bounds);
    EXPECT_DOUBLE_EQ(1.5, source->scale);
    EXPECT_EQ(kDevice, source->pixelSize());
    ASSERT_NE(nullptr, source->node);

    renderer.calls.clear();
    source->node->render(renderer);
    ASSERT_GE(renderer.calls.size(), 2u);
    EXPECT_EQ(kDevice, renderer.calls.front().texture->size());
    EXPECT_EQ(kOutput, renderer.calls.front().rect);
    EXPECT_NE(renderer.calls.front().texture, renderer.calls.back().texture);
    EXPECT_EQ(nullptr, wallpaper->desktopCaptureSource(desktop, "elsewhere"));
}

TEST_F(WallpaperTest, SamplesRegionsFromPicturesAndSolidColours)
{
    EXPECT_FALSE(wallpaper->sampleArea(base::Rect(0, 0, 100, 100)).has_value());

    ui::Bitmap split(128, 128, ui::Bitmap::Format::Argb32Premultiplied);
    for (int y = 0; y < 128; ++y) {
        for (int x = 0; x < 128; ++x)
            split.setPixel(x, y, y < 64 ? 0xffffffffu : 0xff000000u);
    }
    const std::string whiteTopBlackBottom = directory.filePath("white-top-black-bottom.png");
    ASSERT_TRUE(split.savePng(whiteTopBlackBottom));

    int backdropChanges = 0;
    const base::Subscription backdropSub = wallpaper->backdropChanged.connect([&] { ++backdropChanges; });

    showPicture(whiteTopBlackBottom);
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady(); }, std::chrono::seconds(10)));
    EXPECT_GE(backdropChanges, 1);

    const auto top = wallpaper->sampleArea(base::Rect(100, 0, 400, 100));
    ASSERT_TRUE(top.has_value());
    EXPECT_GT(top->red, 250.0);
    EXPECT_GT(top->green, 250.0);
    EXPECT_GT(top->blue, 250.0);

    const auto bottom = wallpaper->sampleArea(base::Rect(100, 860, 400, 100));
    ASSERT_TRUE(bottom.has_value());
    EXPECT_LT(bottom->red, 5.0);
    EXPECT_LT(bottom->green, 5.0);
    EXPECT_LT(bottom->blue, 5.0);

    EXPECT_FALSE(wallpaper->sampleArea(base::Rect()).has_value());
    EXPECT_FALSE(wallpaper->sampleArea(base::Rect(2000, 2000, 100, 100)).has_value());

    // Changing only the bottom half keeps the menu bar's verdict unchanged,
    // while still notifying backdrop observers.
    for (int y = 64; y < 128; ++y) {
        for (int x = 0; x < 128; ++x)
            split.setPixel(x, y, 0xffff0000u);
    }
    const std::string whiteTopRedBottom = directory.filePath("white-top-red-bottom.png");
    ASSERT_TRUE(split.savePng(whiteTopRedBottom));

    int judgementChanges = 0;
    const base::Subscription judgementSub = wallpaper->judgementChanged.connect([&] { ++judgementChanges; });
    const int beforeBackdropChanges = backdropChanges;
    showPicture(whiteTopRedBottom);
    ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady() && backdropChanges > beforeBackdropChanges; },
                               std::chrono::seconds(10)));
    EXPECT_EQ(0, judgementChanges);

    const auto redBottom = wallpaper->sampleArea(base::Rect(100, 860, 400, 100));
    ASSERT_TRUE(redBottom.has_value());
    EXPECT_GT(redBottom->red, 250.0);
    EXPECT_LT(redBottom->green, 5.0);
    EXPECT_LT(redBottom->blue, 5.0);

    // Translucent solid background colour is sampled as opaque over black.
    shell::Wallpaper::Background solid;
    solid.type = 1;
    solid.color = ui::Color {200, 100, 50, 128};
    const int beforeSolid = backdropChanges;
    wallpaper->setBackground(solid);
    EXPECT_GT(backdropChanges, beforeSolid);
    const auto sampledColor = wallpaper->sampleArea(base::Rect(100, 860, 400, 100));
    ASSERT_TRUE(sampledColor.has_value());
    EXPECT_NEAR(200.0 * 128.0 / 255.0, sampledColor->red, 0.5);
    EXPECT_NEAR(100.0 * 128.0 / 255.0, sampledColor->green, 0.5);
    EXPECT_NEAR(50.0 * 128.0 / 255.0, sampledColor->blue, 0.5);
}
