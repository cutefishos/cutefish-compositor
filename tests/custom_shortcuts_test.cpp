// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "accelerators/accelerator.h"
#include "accelerators/accelerator_configuration.h"
#include "accelerators/accelerator_controller.h"
#include "accelerators/accelerator_service.h"
#include "accelerators/custom_shortcuts.h"
#include "base/json.h"
#include "input_test_util.h"

using namespace cutefish;
using namespace cutefish::accelerators;

namespace {

base::json::Value parse(const std::string &json)
{
    return base::json::Value::parse(json).value_or(base::json::Value());
}

class CustomShortcutsTest : public testing::Test
{
protected:
    input_test::TemporaryDirectory directory;
    std::string file = directory.filePath("compositor.conf");
    std::unique_ptr<AcceleratorConfiguration> configuration;
    std::unique_ptr<CustomShortcuts> shortcuts;
    std::unique_ptr<AcceleratorController> controller;
    std::unique_ptr<AcceleratorService> service;
    std::vector<std::string> ran;

    void SetUp() override
    {
        configuration = std::make_unique<AcceleratorConfiguration>(file);
        configuration->initialize();
        shortcuts = std::make_unique<CustomShortcuts>(file);
        controller = std::make_unique<AcceleratorController>(configuration.get(), CommandContext(),
                                                             [] { return false; });
        controller->setCustomShortcuts(shortcuts.get(), [this](const CustomShortcut &shortcut) {
            ran.push_back(shortcut.command);
        });
        service = std::make_unique<AcceleratorService>(configuration.get(), controller.get(),
                                                       nullptr);
        service->setCustomShortcuts(shortcuts.get());
    }

    void TearDown() override
    {
        service.reset();
        controller.reset();
    }

    std::string set(const std::string &id, uint32_t keysym, uint32_t modifiers)
    {
        return parse(service->setCustomShortcutAccelerator(id, 0, keysym, modifiers))["result"]
                .toString();
    }
};

} // namespace

TEST(CustomShortcuts, PersistInOrderAndNeverShareAKey)
{
    input_test::TemporaryDirectory directory;
    const std::string file = directory.filePath("compositor.conf");
    {
        CustomShortcuts shortcuts(file);
        const std::string terminal = shortcuts.add("Terminal", "cutefish-terminal");
        const std::string notes = shortcuts.add("Notes", "text-editor ~/notes.txt");
        const std::string gone = shortcuts.add("Gone", "true");
        EXPECT_EQ("custom-1", terminal);
        EXPECT_TRUE(shortcuts.setAccelerator(terminal, Accelerator(XKB_KEY_t, MetaDown | AltDown)));
        EXPECT_FALSE(shortcuts.setAccelerator(notes, Accelerator(XKB_KEY_t, MetaDown | AltDown)));
        EXPECT_TRUE(shortcuts.setAccelerator(notes, Accelerator(XKB_KEY_F7, NoModifier)));
        EXPECT_TRUE(shortcuts.remove(gone));
        EXPECT_FALSE(shortcuts.remove(gone));
        EXPECT_FALSE(shortcuts.update("custom-99", "x", "y"));
    }

    CustomShortcuts shortcuts(file);
    ASSERT_EQ(2u, shortcuts.shortcuts().size());
    EXPECT_EQ("Terminal", shortcuts.shortcuts()[0].name);
    EXPECT_EQ("text-editor ~/notes.txt", shortcuts.shortcuts()[1].command);
    const CustomShortcut *found = shortcuts.find(Accelerator(XKB_KEY_t, MetaDown | AltDown));
    ASSERT_NE(nullptr, found);
    EXPECT_EQ("custom-1", found->id);
    EXPECT_EQ("custom-3", shortcuts.add("Next", "true"));

    EXPECT_TRUE(shortcuts.setAccelerator("custom-1", std::nullopt));
    EXPECT_EQ(nullptr, shortcuts.find(Accelerator(XKB_KEY_t, MetaDown | AltDown)));
}

TEST_F(CustomShortcutsTest, TheKeyRunsTheCommandUnlessRecordingOrEmpty)
{
    const std::string id = shortcuts->add("Terminal", "cutefish-terminal");
    ASSERT_EQ("success", set(id, XKB_KEY_t, MetaDown | AltDown));

    EXPECT_TRUE(controller->process(Accelerator(XKB_KEY_t, MetaDown | AltDown)));
    EXPECT_EQ((std::vector<std::string>{"cutefish-terminal"}), ran);

    controller->setPreventProcessingAccelerators(true);
    EXPECT_FALSE(controller->process(Accelerator(XKB_KEY_t, MetaDown | AltDown)));
    controller->setPreventProcessingAccelerators(false);

    shortcuts->update(id, "Terminal", "");
    EXPECT_FALSE(controller->process(Accelerator(XKB_KEY_t, MetaDown | AltDown)));
    EXPECT_EQ(1u, ran.size());

    shortcuts->update(id, "Terminal", "xterm");
    ASSERT_EQ("success", parse(service->clearCustomShortcutAccelerator(id))["result"].toString());
    EXPECT_FALSE(controller->process(Accelerator(XKB_KEY_t, MetaDown | AltDown)));
    EXPECT_EQ(1u, ran.size());
}

TEST_F(CustomShortcutsTest, ServiceValidatesAndKeepsActionsAndCustomShortcutsApart)
{
    const std::string first = parse(service->addCustomShortcut("First", "one"))["id"].toString();
    const std::string second = parse(service->addCustomShortcut("Second", "two"))["id"].toString();
    ASSERT_FALSE(first.empty());

    EXPECT_EQ("not-found", set("custom-99", XKB_KEY_k, MetaDown));
    EXPECT_EQ("missing-modifier", set(first, XKB_KEY_k, NoModifier));
    EXPECT_EQ("shift-only-not-allowed", set(first, XKB_KEY_k, ShiftDown));
    EXPECT_EQ("key-not-allowed", set(first, XKB_KEY_Super_L, NoModifier));

    base::json::Value answer = parse(service->setCustomShortcutAccelerator(first, 0, XKB_KEY_Down,
                                                                           MetaDown));
    EXPECT_EQ("conflict", answer["result"].toString());
    EXPECT_EQ("window-minimize", answer["conflictAction"].toString());

    EXPECT_EQ("non-meta-accelerator-warning", set(first, XKB_KEY_k, ControlDown | AltDown));
    EXPECT_EQ("success", set(first, XKB_KEY_k, ControlDown | AltDown));
    EXPECT_EQ("success", set(second, XKB_KEY_F7, NoModifier));

    answer = parse(service->setCustomShortcutAccelerator(second, 0, XKB_KEY_k,
                                                         ControlDown | AltDown));
    EXPECT_EQ("conflict", answer["result"].toString());
    EXPECT_EQ(first, answer["conflictAction"].toString());

    answer = parse(service->addAccelerator("toggle-maximized", 0, XKB_KEY_k, ControlDown | AltDown));
    EXPECT_EQ("conflict", answer["result"].toString());
    EXPECT_EQ(first, answer["conflictAction"].toString());

    const base::json::Value listed = parse(service->accelerators());
    const base::json::Value::Array custom = listed["custom"].toArray();
    ASSERT_EQ(2u, custom.size());
    EXPECT_EQ("First", custom[0]["name"].toString());
    EXPECT_EQ("one", custom[0]["command"].toString());
    EXPECT_EQ("k", custom[0]["accelerators"].toArray()[0]["keyName"].toString());
    EXPECT_EQ("two", custom[1]["command"].toString());

    EXPECT_EQ("success", parse(service->updateCustomShortcut(second, "2nd", "2"))["result"].toString());
    EXPECT_EQ("2nd", shortcuts->shortcut(second)->name);
    EXPECT_EQ("success", parse(service->removeCustomShortcut(second))["result"].toString());
    EXPECT_EQ("not-found", parse(service->removeCustomShortcut(second))["result"].toString());
}

TEST_F(CustomShortcutsTest, RestoringDefaultsLeavesTheCustomShortcutItsKey)
{
    const Accelerator metaDown(XKB_KEY_Down, MetaDown);
    const std::string id = shortcuts->add("Mine", "mine");
    ASSERT_EQ("success",
              parse(service->removeAccelerator("window-minimize", XKB_KEY_Down, MetaDown))["result"]
                      .toString());
    ASSERT_EQ("success", set(id, XKB_KEY_Down, MetaDown));

    EXPECT_EQ("restore-success-with-conflicts",
              parse(service->restoreDefault("window-minimize"))["result"].toString());
    EXPECT_EQ(nullptr, configuration->findAcceleratorAction(metaDown));

    EXPECT_EQ("restore-success-with-conflicts",
              parse(service->restoreAllDefaults())["result"].toString());
    EXPECT_EQ(nullptr, configuration->findAcceleratorAction(metaDown));
    EXPECT_TRUE(controller->process(metaDown));
    EXPECT_EQ((std::vector<std::string>{"mine"}), ran);

    // The removal is saved, so the next start keeps the key with the custom shortcut too.
    AcceleratorConfiguration reloaded(file);
    reloaded.initialize();
    EXPECT_EQ(nullptr, reloaded.findAcceleratorAction(metaDown));
}
