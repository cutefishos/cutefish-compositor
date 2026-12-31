// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_COMMON_FILE_THEME_ICON_H_
#define CUTEFISH_SHELL_COMMON_FILE_THEME_ICON_H_

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ui/icon.h"

namespace cutefish::shell {

// Reads icon files on the pool: a bundle's icon may sit on a mounted disk image
// whose reads can hang.
class FileThemeIcon : public ui::ThemeIcon
{
public:
    explicit FileThemeIcon(std::string name = {}, double size = 32, std::string fallback = {},
                           std::optional<ui::Color> tint = std::nullopt);
    ~FileThemeIcon() override;

    static void reloadThemeIcons();
    static void preload(std::vector<std::string> names, int size, double scale, std::function<void()> done = {});
    // When false, `ready` runs here once the icon is in the cache.
    static bool isReady(const std::string &name, int size, double scale, std::function<void()> ready);

protected:
    void paint(ui::Painter &painter) override;

private:
    struct IconCheck
    {
        std::string name;
        std::string theme;
        int size;
        double scale;
        std::size_t generation;
        bool available;
    };

    std::string m_fallback;
    std::optional<IconCheck> m_iconCheck;
    std::optional<ui::Color> m_tint;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_COMMON_FILE_THEME_ICON_H_
