// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/renderer.h"

#include <algorithm>

namespace cutefish::render {

namespace {
std::optional<Color> s_opaqueBackdrop;
bool s_glassDisabled = false;
Color s_glassFrost;
}

bool glassDisabled()
{
    return s_glassDisabled;
}

Color glassFrost()
{
    return s_glassFrost;
}

void setGlassDisabled(bool disabled, Color frost)
{
    s_glassDisabled = disabled;
    s_glassFrost = frost;
}

std::optional<Color> opaqueBackdrop()
{
    return s_opaqueBackdrop;
}

void setOpaqueBackdrop(std::optional<Color> color)
{
    s_opaqueBackdrop = color;
}

const Renderer::TextureSet *Renderer::findCachedTextureSet(const std::string &key)
{
    const auto found =
        std::find_if(m_textureCache.begin(), m_textureCache.end(), [&](const auto& item) {
            return item.key == key;
        });
    if (found == m_textureCache.end())
        return nullptr;
    m_textureCache.splice(m_textureCache.begin(), m_textureCache, found);
    return &m_textureCache.front().textures;
}

const Renderer::TextureSet &Renderer::storeCachedTextureSet(const std::string &key, TextureSet textures)
{
    ++m_textureCacheMisses;
    uint64_t bytes = 0;
    for (const auto& texture : textures) {
        if (texture)
            bytes += uint64_t(std::max(texture->size().width(), 0)) * uint64_t(std::max(texture->size().height(), 0)) * 4;
    }
    while (!m_textureCache.empty()
           && (m_textureCache.size() >= textureCacheLimit
               || m_textureCacheBytes + bytes > textureCacheByteLimit)) {
        m_textureCacheBytes -= m_textureCache.back().bytes;
        m_textureCache.pop_back();
    }
    m_textureCacheBytes += bytes;
    m_textureCache.push_front({key, std::move(textures), bytes});
    return m_textureCache.front().textures;
}

const Renderer::TextureSet& Renderer::cachedTextureSet(const std::string& key,
                                                       const std::function<TextureSet()>& make)
{
    if (const TextureSet *found = findCachedTextureSet(key))
        return *found;
    // Factory only rasterizes/uploads; it must not call back into the scene.
    return storeCachedTextureSet(key, make());
}

} // namespace cutefish::render
