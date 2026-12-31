// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cursor/cursor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <string>
#include <utility>

#include "base/timer.h"
#include "input/seat.h"
#include "input/types.h"

namespace cutefish::cursor {

namespace {

// Logical pixels a shaken cursor grows to, and by how much at least.
constexpr double kMagnifiedSize = 120;
constexpr double kLeastMagnification = 3;
// How long it stays large after the last shake.
constexpr double kMagnifiedHoldMs = 300;
// The largest image a cursor file may hold.
constexpr int kLargestArtwork = 256;

} // namespace

class Cursor::ImageNode final : public scene::Node
{
public:
    explicit ImageNode(int size)
        : scene::Node("system-cursor")
        , m_size(size)
    {
        m_timer.setSingleShot(true);
        m_timer.onTimeout = [this] {
            m_frame = (m_frame + 1) % m_frames.size();
            if (onFrameChanged)
                onFrameChanged();
            else
                notifyChanged();
            startTimer();
        };
    }

    void setDensity(int density)
    {
        if (density == m_density)
            return;
        m_density = density;
        m_timer.stop();
        m_frames.clear();
    }

    int density() const { return m_density; }

    bool setTheme(const std::string &theme, int size)
    {
        if (m_theme == theme && m_size == size)
            return false;
        m_theme = theme;
        m_size = size;
        m_timer.stop();
        m_frames.clear();
        m_loaded.clear();
        return true;
    }

    // 1 is the normal size. `largest` picks the artwork, so it is loaded only once.
    void setMagnification(double factor, double largest)
    {
        const int pixels = factor > 1
                ? std::min(kLargestArtwork, int(std::ceil(m_size * m_density * largest)))
                : 0;
        m_magnification = factor;
        if (pixels != m_artworkPixels) {
            m_artworkPixels = pixels;
            loadArtwork();
        }
        if (!isMagnified() && !m_frames.empty())
            setGeometry(base::Rect(position(), normalSize()));
    }

    // Where the current image goes for a pointer at `position`.
    base::RectF imageRect(const base::PointF &position) const
    {
        const Frame *frame = currentFrame();
        if (!frame)
            return {};
        const double scale = isMagnified()
                ? m_magnification * m_frames.front().image.width() / m_density / frame->image.width()
                : 1.0 / m_density;
        return base::RectF(position - base::PointF(frame->hotspot) * scale,
                           base::SizeF(frame->image.size()) * scale);
    }

    void setPointerPosition(const base::PointF &position)
    {
        if (isMagnified()) {
            const base::RectF image = imageRect(position);
            const base::Rect bounds = image.toEnclosingRect();
            m_magnifiedImage = image.translated(base::PointF() - base::PointF(bounds.topLeft()));
            setGeometry(bounds);
            notifyChanged();
            return;
        }
        const base::Point integral = position.toPoint();
        const base::PointF remainder = position - base::PointF(integral);
        if (!input::fuzzyEqual(remainder, m_fractionalOffset)) {
            m_fractionalOffset = remainder;
            notifyChanged();
        }
        setPosition(integral - hotspot());
    }

    void setShape(input::CursorShape shape, bool visible)
    {
        if (shape != m_shape || m_frames.empty()) {
            m_timer.stop();
            m_shape = shape;
            m_frames = frames(shape, m_size * m_density);
            m_frame = 0;
            if (!m_frames.empty())
                setGeometry(base::Rect(position(), normalSize()));
            loadArtwork();
            notifyChanged();
        }
        m_wantsDisplay = visible;
        setVisible(visible && !m_frames.empty());
        if (!isVisible())
            m_timer.stop();
        else if (m_frames.size() > 1 && !m_timer.isActive())
            startTimer();
    }

    base::Point hotspot() const
    {
        return m_frames.empty() ? base::Point()
                                : (base::PointF(m_frames.front().hotspot) / m_density).toPoint();
    }

    // The magnified one while magnified.
    const Frame *currentFrame() const
    {
        if (isMagnified() && !m_frames.empty())
            return &m_artwork[m_frame % m_artwork.size()];
        return m_frame < m_frames.size() ? &m_frames[m_frame] : nullptr;
    }

    std::function<void()> onFrameChanged;

    bool wantsDisplay() const { return m_wantsDisplay && !m_frames.empty(); }

    Content content() const override
    {
        return m_frames.empty() ? Content::None : Content::Translucent;
    }

protected:
    void paint(render::Renderer &renderer, const base::Rect &geometry) const override
    {
        if (m_frames.empty())
            return;
        const std::string key = "cursor:" + m_theme + ":" + resourceName(m_shape) + ":"
                + std::to_string(isMagnified() ? m_artworkPixels : m_size * m_density);
        const auto &frames = isMagnified() ? m_artwork : m_frames;
        const auto &textures = renderer.cachedTextureSet(key, [&] {
            render::Renderer::TextureSet result;
            for (const auto &frame : frames) {
                const auto image = frame.image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
                result.push_back(render::labelled(renderer.createTexture(image.size(),
                                                                         image.constBits(), int(image.stride()),
                                                                         render::PixelFormat::Rgba8888),
                                                  "cursor"));
            }
            return result;
        });
        const size_t index = m_frame % frames.size();
        if (index < textures.size() && textures[index])
            renderer.drawTextureF(textures[index].get(),
                                  isMagnified() ? m_magnifiedImage.translated(
                                                          base::PointF(geometry.topLeft()))
                                                : base::RectF(geometry).translated(m_fractionalOffset));
    }

private:
    void startTimer() { m_timer.start(std::chrono::milliseconds(m_frames[m_frame].delayMs)); }

    bool isMagnified() const { return m_magnification > 1 && !m_artwork.empty(); }

    base::Size normalSize() const
    {
        return (base::SizeF(m_frames.front().image.size()) / m_density).toSize();
    }

    void loadArtwork()
    {
        m_artwork.clear();
        if (m_artworkPixels > 0)
            m_artwork = frames(m_shape, m_artworkPixels);
    }

    std::vector<Frame> frames(input::CursorShape shape, int pixels)
    {
        auto &loaded = m_loaded[{shape, pixels}];
        if (loaded.empty())
            loaded = load(shape, pixels, m_theme);
        return loaded;
    }

    int m_size;
    std::string m_theme = "default";
    std::map<std::pair<input::CursorShape, int>, std::vector<Frame>> m_loaded;
    int m_density = 1;
    base::PointF m_fractionalOffset;
    input::CursorShape m_shape = input::CursorShape::Hidden;
    std::vector<Frame> m_frames;
    size_t m_frame = 0;
    double m_magnification = 1;
    int m_artworkPixels = 0;
    std::vector<Frame> m_artwork;
    // Relative to the geometry, which is in whole pixels.
    base::RectF m_magnifiedImage;
    bool m_wantsDisplay = false;
    base::Timer m_timer;
};

Cursor::Cursor(input::Seat &seat, scene::Node &container, int size)
    : clock([] {
        return std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
    })
    , m_trackedPosition(seat.cursorPosition())
    , m_seat(seat)
    , m_container(container)
    , m_node(static_cast<ImageNode *>(container.addChild(std::make_unique<ImageNode>(size))))
{
    m_seat.addObserver(this);
    m_node->onFrameChanged = [this] {
        if (!m_hardware || !pushToSink())
            updatePresentation();
    };
    onCursorChanged();
}

Cursor::~Cursor()
{
    m_seat.removeObserver(this);
    m_container.removeChild(m_node);
}

base::Point Cursor::deviceHotspot() const
{
    const Frame *frame = m_node->currentFrame();
    if (!frame)
        return {};
    const double ratio = m_scale / m_node->density();
    return base::Point(int(std::floor(frame->hotspot.x() * ratio)),
                       int(std::floor(frame->hotspot.y() * ratio)));
}

void Cursor::setHeld(bool held)
{
    if (m_held == held)
        return;
    if (held)
        endMagnification();
    m_held = held;
    // The sink needs the position before the image, so it shows on the right output first.
    if (!held && m_sink)
        m_sink->moveCursor(m_seat.cursorPosition());
    updatePresentation();
    onCursorPositionChanged();
}

base::RectF Cursor::captureBounds() const
{
    if (!m_node->wantsDisplay())
        return {};
    return m_node->imageRect(m_seat.cursorPosition());
}

void Cursor::paintForCapture(render::Renderer &renderer) const
{
    if (!m_node->wantsDisplay())
        return;
    const auto *frame = m_node->currentFrame();
    const auto image = frame->image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
    auto texture = renderer.createTexture(image.size(), image.constBits(),
                                          int(image.stride()), render::PixelFormat::Rgba8888);
    if (texture)
        renderer.drawTextureF(texture.get(), m_node->imageRect(m_seat.cursorPosition()));
}

void Cursor::setScale(double scale)
{
    if (m_scale == scale)
        return;
    m_scale = scale;
    m_node->setDensity(int(std::ceil(scale)));
    onCursorChanged();
}

void Cursor::setTheme(const std::string &theme, int size)
{
    m_theme = validThemeName(theme) ? theme : "default";
    m_size = std::clamp(size, 16, 64);
    // Preferences reloads on any config write; reprogramming the plane blinks the cursor.
    if (!m_node->setTheme(m_theme, m_size))
        return;
    onCursorChanged();
    if (themeChanged)
        themeChanged();
}

void Cursor::setSink(render::CursorSink *sink)
{
    if (m_sink == sink)
        return;
    if (m_sink && m_hardware)
        m_sink->hideCursor();
    m_sink = sink;
    m_hardware = false;
    updatePresentation();
    onCursorPositionChanged();
}

bool Cursor::pushToSink()
{
    const Frame *frame = m_node->currentFrame();
    if (!m_sink || !frame)
        return false;

    // A fractional scale uses the plane too, with the next larger artwork scaled down.
    ui::Bitmap image = frame->image.converted(ui::Bitmap::Format::Argb32Premultiplied);
    const double ratio = m_scale / m_node->density();
    const base::Size deviceSize(int(std::floor(image.width() * ratio)),
                                int(std::floor(image.height() * ratio)));
    if (deviceSize.isEmpty())
        return false;
    if (deviceSize != image.size())
        image = image.scaled(deviceSize);
    render::CursorImage cursorImage;
    cursorImage.pixels = image.constBits();
    cursorImage.size = image.size();
    cursorImage.stride = static_cast<int>(image.stride());
    cursorImage.hotspot = deviceHotspot();
    return m_sink->setCursorImage(cursorImage);
}

void Cursor::updatePresentation()
{
    if (m_held) {
        m_hardware = false;
        m_node->setVisible(false);
        return;
    }
    // A client cursor surface composites through the seat's container, so the
    // plane has to give the cursor back rather than draw a second one.
    // Neither does a magnified one fit on the plane.
    const bool wantsHardware = m_sink && !m_magnified && m_node->wantsDisplay();
    m_hardware = wantsHardware && pushToSink();

    if (m_sink && !m_hardware)
        m_sink->hideCursor();
    m_node->setVisible(m_node->wantsDisplay() && !m_hardware);
}

void Cursor::refresh()
{
    // Drop the plane first: pushToSink() is skipped while the image is
    // unchanged, and the point here is to reprogram it regardless.
    if (m_sink && !m_held)
        m_sink->hideCursor();
    m_hardware = false;
    onCursorChanged();
}

void Cursor::onCursorChanged()
{
    const auto override = m_seat.cursorOverride();
    const auto client = m_seat.clientCursorShape();
    const bool touched = m_seat.cursorHiddenByTouch();
    const bool standIn = m_magnified && standsInForClient();
    const bool visible =
            !touched && (override || client || standIn || !m_seat.hasClientCursorRequest());
    if (auto *container = m_seat.cursorContainer())
        container->setVisible(!override && !touched && !standIn);
    m_node->setShape(standIn ? input::CursorShape::Default
                             : override.value_or(client.value_or(m_seat.compositorCursorShape())),
                     visible);
    // Hidden by its program: no frame would shrink it again.
    if (m_magnified && !m_node->wantsDisplay()) {
        endMagnification();
        return;
    }
    updatePresentation();
    onCursorPositionChanged();
}

bool Cursor::standsInForClient() const
{
    return !m_seat.cursorOverride() && !m_seat.clientCursorShape() && m_seat.hasClientCursor()
            && !m_seat.cursorHiddenByTouch();
}

double Cursor::largestMagnification() const
{
    return std::max(kLeastMagnification, kMagnifiedSize / m_size);
}

void Cursor::setShakeToLocate(bool enabled)
{
    m_shakeToLocate = enabled;
    if (!enabled)
        endMagnification();
}

void Cursor::trackShake()
{
    const base::PointF position = m_seat.cursorPosition();
    if (position == m_trackedPosition)
        return;
    m_trackedPosition = position;
    // With a button down it is drawing or dragging.
    if (!m_shakeToLocate || m_held || m_seat.pressedButtons() != input::NoButton) {
        m_shake.reset();
        return;
    }
    const double now = clock();
    if (!m_shake.move(position, now))
        return;
    m_lastShake = now;
    if (m_magnified || !(m_node->wantsDisplay() || standsInForClient()))
        return;
    m_magnified = true;
    m_magnification.reset(now, 1, largestMagnification());
    onCursorChanged();
    m_node->requestFrame();
}

void Cursor::advance(double frameTimeMs)
{
    if (!m_magnified)
        return;
    const double largest = largestMagnification();
    const double target = frameTimeMs - m_lastShake < kMagnifiedHoldMs ? largest : 1;
    if (target != m_magnification.target())
        m_magnification.retarget(frameTimeMs, target);
    const double factor = m_magnification.value(frameTimeMs);
    if (target == 1 && factor < 1.02) {
        endMagnification();
        return;
    }
    m_node->setMagnification(factor, largest);
    m_node->setPointerPosition(m_seat.cursorPosition());
    m_node->requestFrame();
}

void Cursor::endMagnification()
{
    if (!m_magnified)
        return;
    m_magnified = false;
    m_shake.reset();
    m_node->setMagnification(1, 1);
    // The sink needs the position before the image, so it shows on the right output first.
    if (m_sink && !m_held)
        m_sink->moveCursor(m_seat.cursorPosition());
    onCursorChanged();
}

void Cursor::onCursorPositionChanged()
{
    trackShake();
    if (m_hardware) {
        // The sink maps the logical position onto each output itself.
        m_sink->moveCursor(m_seat.cursorPosition());
        return;
    }
    m_node->setPointerPosition(m_seat.cursorPosition());
}

} // namespace cutefish::cursor
