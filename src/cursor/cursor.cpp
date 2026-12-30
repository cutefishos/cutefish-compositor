// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cursor/cursor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <utility>

#include "base/timer.h"
#include "input/seat.h"
#include "input/types.h"

namespace cutefish::cursor {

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
                notifyBoundedChanged();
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

    void setPointerPosition(const base::PointF &position)
    {
        const base::Point integral = position.toPoint();
        const base::PointF remainder = position - base::PointF(integral);
        if (!input::fuzzyEqual(remainder, m_fractionalOffset)) {
            m_fractionalOffset = remainder;
            // At either fractional position the entire visible artwork is
            // enclosed by localWakeBounds; the integral move below will
            // separately carry both old and new positions.
            notifyBoundedChanged();
        }
        setPosition(integral - hotspot());
    }

    void setShape(input::CursorShape shape, bool visible)
    {
        if (shape != m_shape || m_frames.empty()) {
            m_timer.stop();
            m_shape = shape;
            m_frames = frames(shape);
            m_boundedArtwork = !m_frames.empty() && std::ranges::all_of(m_frames, [this](const Frame &frame) {
                return frame.image.size() == m_frames.front().image.size()
                        && frame.hotspot == m_frames.front().hotspot;
            });
            m_frame = 0;
            if (!m_frames.empty())
                setGeometry(base::Rect(
                        position(),
                        (base::SizeF(m_frames.front().image.size()) / m_density).toSize()));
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

    const Frame *currentFrame() const
    {
        return m_frame < m_frames.size() ? &m_frames[m_frame] : nullptr;
    }

    std::function<void()> onFrameChanged;
    void notifyFramePixelsChanged() const { notifyBoundedChanged(); }

    bool wantsDisplay() const { return m_wantsDisplay && !m_frames.empty(); }

    bool isSystemCursorNode() const override { return true; }

    Content content() const override
    {
        return m_frames.empty() ? Content::None : Content::Translucent;
    }

protected:
    std::optional<base::Rect> localWakeBounds() const override
    {
        // The software geometry uses the first frame; capture and a native
        // cursor use the current frame's hotspot. Variable-sized artwork
        // must retain the conservative unscoped wake.
        if (!m_boundedArtwork || m_frames.empty())
            return std::nullopt;
        const auto bounds = absolutePaintBounds();
        if (bounds.isEmpty())
            return bounds;
        // Enclose the fractional pointer offset, rounded artwork geometry
        // and native hotspot. Private cursor admission uses matching scale.
        return bounds.adjusted(-2, -2, 2, 2);
    }

    void paint(render::Renderer &renderer, const base::Rect &geometry) const override
    {
        if (m_frames.empty())
            return;
        const std::string key = "cursor:" + m_theme + ":" + resourceName(m_shape) + ":"
                + std::to_string(m_size * m_density);
        const auto &textures = renderer.cachedTextureSet(key, [&] {
            render::Renderer::TextureSet result;
            for (const auto &frame : m_frames) {
                const auto image = frame.image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
                result.push_back(render::labelled(renderer.createTexture(image.size(),
                                                                         image.constBits(), int(image.stride()),
                                                                         render::PixelFormat::Rgba8888),
                                                  "cursor"));
            }
            return result;
        });
        if (m_frame < textures.size() && textures[m_frame])
            renderer.drawTextureF(textures[m_frame].get(),
                                  base::RectF(geometry).translated(m_fractionalOffset));
    }

private:
    void startTimer() { m_timer.start(std::chrono::milliseconds(m_frames[m_frame].delayMs)); }

    std::vector<Frame> frames(input::CursorShape shape)
    {
        const int pixels = m_size * m_density;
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
    bool m_wantsDisplay = false;
    bool m_boundedArtwork = false;
    base::Timer m_timer;
};

Cursor::Cursor(input::Seat &seat, scene::Node &container, int size)
    : m_seat(seat)
    , m_container(container)
    , m_node(static_cast<ImageNode *>(container.addChild(std::make_unique<ImageNode>(size))))
{
    m_seat.addObserver(this);
    m_node->onFrameChanged = [this] {
        m_deviceImage.reset();
        if (!m_hardware || !pushToSink()) {
            updatePresentation();
            // An animation changes pixels even when the position and
            // visibility stay the same. Wake composition (or its atomic
            // cursor plan) just as a software cursor movement would.
            if (!m_hardware && m_node->isVisible())
                m_node->notifyFramePixelsChanged();
        }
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
    const auto *frame = m_node->currentFrame();
    return base::RectF(m_seat.cursorPosition() - base::PointF(frame->hotspot) / m_node->density(),
                       base::SizeF(frame->image.size()) / m_node->density());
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
        renderer.drawTextureF(
                texture.get(),
                base::RectF(m_seat.cursorPosition() - base::PointF(frame->hotspot) / m_node->density(),
                            base::SizeF(image.size()) / m_node->density()));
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

std::shared_ptr<const render::CursorImageStorage> Cursor::deviceImage() const
{
    if (m_deviceImage)
        return m_deviceImage;
    const Frame *frame = m_node->currentFrame();
    if (!frame)
        return {};

    // Fractional scale uses the next larger artwork scaled down, as in the
    // legacy cursor sink. Keep the result immutable across shape/move plans.
    ui::Bitmap image = frame->image.converted(ui::Bitmap::Format::Argb32Premultiplied);
    const double ratio = m_scale / m_node->density();
    const base::Size deviceSize(int(std::floor(image.width() * ratio)),
                                int(std::floor(image.height() * ratio)));
    if (deviceSize.isEmpty())
        return {};
    if (deviceSize != image.size())
        image = image.scaled(deviceSize);
    if (image.isNull() || !image.constBits())
        return {};
    const size_t rowBytes = size_t(image.width()) * 4;
    if (image.stride() < rowBytes)
        return {};

    auto owned = std::make_shared<render::CursorImageStorage>();
    owned->size = image.size();
    owned->hotspot = deviceHotspot();
    owned->pixels.resize(rowBytes * size_t(image.height()));
    for (int row = 0; row < image.height(); ++row)
        std::memcpy(owned->pixels.data() + size_t(row) * rowBytes,
                    image.constBits() + size_t(row) * image.stride(), rowBytes);
    m_deviceImage = std::move(owned);
    return m_deviceImage;
}

render::CursorSnapshot Cursor::snapshot() const
{
    const auto position = m_seat.cursorPosition();
    if (m_held || !m_node->wantsDisplay())
        return {{}, position, {}, m_scale};
    return {deviceImage(), position, captureBounds(), m_scale};
}

const scene::Node *Cursor::systemNode() const
{
    return m_node;
}

bool Cursor::pushToSink()
{
    if (!m_sink)
        return false;
    const auto image = deviceImage();
    if (!image)
        return false;
    // The router has no pointer observer while the globally verified
    // software cursor is selected. Seed the actual seat position, not its
    // cached last hardware position, before programming a new image.
    m_sink->prepareCursorPosition(m_seat.cursorPosition());
    return m_sink->setCursorImage(image->view());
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
    const bool wantsHardware = m_sink && m_node->wantsDisplay();
    m_hardware = wantsHardware && pushToSink();

    if (m_sink && !m_hardware)
        m_sink->hideCursor();
    if (!m_hardware)
        m_node->setPointerPosition(m_seat.cursorPosition());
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
    m_deviceImage.reset();
    const auto override = m_seat.cursorOverride();
    const auto client = m_seat.clientCursorShape();
    const bool touched = m_seat.cursorHiddenByTouch();
    const bool visible = !touched && (override || client || !m_seat.hasClientCursorRequest());
    if (auto *container = m_seat.cursorContainer())
        container->setVisible(!override && !touched);
    m_node->setShape(override.value_or(client.value_or(m_seat.compositorCursorShape())), visible);
    updatePresentation();
    onCursorPositionChanged();
}

void Cursor::onCursorPositionChanged()
{
    if (m_hardware) {
        // The sink maps the logical position onto each output itself.
        m_sink->moveCursor(m_seat.cursorPosition());
        return;
    }
    m_node->setPointerPosition(m_seat.cursorPosition());
}

} // namespace cutefish::cursor
