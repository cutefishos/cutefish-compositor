// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "base/desktop_entry.h"
#include "shell/dock/recent_documents.h"

namespace cutefish::shell {
namespace {

constexpr const char *kXbel = R"(<?xml version="1.0" encoding="UTF-8"?>
<xbel version="1.0"
      xmlns:bookmark="http://www.freedesktop.org/standards/desktop-bookmarks"
      xmlns:mime="http://www.freedesktop.org/standards/shared-mime-info">
  <bookmark href="file:///home/u/Work/seed" added="2026-12-01T10:00:00Z" modified="2026-12-01T10:00:00Z" visited="2026-12-01T10:00:00Z">
    <info>
      <metadata owner="http://freedesktop.org">
        <mime:mime-type type="inode/directory"/>
        <bookmark:applications>
          <bookmark:application name="rscode" exec="&apos;rscode %u&apos;" modified="2026-12-01T10:00:00Z" count="1"/>
        </bookmark:applications>
      </metadata>
    </info>
  </bookmark>
  <bookmark href="file:///home/u/a%20b%26c.txt" modified="2026-12-03T10:00:00Z">
    <info>
      <metadata owner="http://freedesktop.org">
        <mime:mime-type type="text/plain"/>
        <bookmark:applications>
          <bookmark:application name="gedit" exec="&apos;gedit %u&apos;" modified="2026-12-03T10:00:00Z" count="2"/>
          <bookmark:application name="RSCode" exec="&apos;/opt/rscode/rscode %u&apos;" modified="2026-12-02T10:00:00Z" count="1"/>
        </bookmark:applications>
      </metadata>
    </info>
  </bookmark>
  <bookmark href="sftp://host/remote" modified="2026-12-04T10:00:00Z"/>
</xbel>
)";

base::DesktopEntry rscode()
{
    base::DesktopEntry entry;
    entry.id = "com.rokartur.rscode.desktop";
    entry.name = "RSCode";
    entry.exec = "/home/u/.local/bin/rscode-fix %F";
    return entry;
}

TEST(RecentDocumentsTest, ParsesLocalBookmarks)
{
    const auto documents = RecentDocuments::parse(kXbel);
    ASSERT_EQ(documents.size(), 2u);
    EXPECT_EQ(documents[0].path, "/home/u/Work/seed");
    EXPECT_EQ(documents[0].mimeType, "inode/directory");
    ASSERT_EQ(documents[0].applications.size(), 1u);
    EXPECT_EQ(documents[0].applications[0].exec, "'rscode %u'");
    EXPECT_EQ(documents[1].path, "/home/u/a b&c.txt");
    EXPECT_EQ(documents[1].applications.size(), 2u);
}

TEST(RecentDocumentsTest, MatchesTheApplicationByNameIdOrProgram)
{
    const base::DesktopEntry entry = rscode();
    EXPECT_TRUE(RecentDocuments::matches({"rscode", "", ""}, entry));
    EXPECT_TRUE(RecentDocuments::matches({"Other", "'/usr/bin/rscode-fix %u'", ""}, entry));
    EXPECT_FALSE(RecentDocuments::matches({"gedit", "'gedit %u'", ""}, entry));
}

TEST(RecentDocumentsTest, IgnoresMalformedInput)
{
    EXPECT_TRUE(RecentDocuments::parse("").empty());
    EXPECT_TRUE(RecentDocuments::parse("<bookmark").empty());
    EXPECT_TRUE(RecentDocuments::parse("<bookmarks><bookmark href=\"file:///x\"").empty());
}

} // namespace
} // namespace cutefish::shell
