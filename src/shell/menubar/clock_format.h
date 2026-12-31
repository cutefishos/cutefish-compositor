// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_MENUBAR_CLOCK_FORMAT_H_
#define CUTEFISH_SHELL_MENUBAR_CLOCK_FORMAT_H_

#include <string>

#include "base/locale.h"

namespace cutefish::shell::clock_format {

std::string pattern(const std::string &localeName, bool twentyFourHour);

// The day in full, in the locale's order: "Mittwoch, 30. Dezember".
std::string longDate(const std::string &localeName, const base::CalendarDate &date);

// Empty when the pattern has a field that format cannot show.
std::string toLocaleFormat(const std::string &icuPattern);

bool showsSeconds(const std::string &format);

} // namespace cutefish::shell::clock_format

#endif // CUTEFISH_SHELL_MENUBAR_CLOCK_FORMAT_H_
