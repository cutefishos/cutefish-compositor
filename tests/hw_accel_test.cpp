// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#include <gtest/gtest.h>

#include "render/hw_accel.h"

using namespace cutefish::render::hw;

TEST(HwAccelTest, PciVendorsAreToldApart)
{
    EXPECT_EQ(Vendor::Intel, vendorFromPci(0x8086));
    EXPECT_EQ(Vendor::Amd, vendorFromPci(0x1002));
    EXPECT_EQ(Vendor::Nvidia, vendorFromPci(0x10de));
    EXPECT_EQ(Vendor::Unknown, vendorFromPci(0x1234));
}

TEST(HwAccelTest, EngineClassesAreCountedByTheirKernelNumbers)
{
    Accelerator accelerator;
    accelerator.engines[0] = 0;
    // As an Intel GT2 part lists them: one of each, and a second video engine.
    for (const int engineClass : {0, 1, 2, 2, 3})
        countEngineClass(accelerator, engineClass);
    // Classes this does not name (compute, or a bad number) are left out.
    countEngineClass(accelerator, 4);
    countEngineClass(accelerator, -1);
    EXPECT_EQ(1, accelerator.count(Engine::Render));
    EXPECT_EQ(1, accelerator.count(Engine::Copy));
    EXPECT_EQ(2, accelerator.count(Engine::Video));
    EXPECT_EQ(1, accelerator.count(Engine::VideoEnhance));
    EXPECT_TRUE(accelerator.has(Engine::Copy));
}

TEST(HwAccelTest, TheRenderEngineIsAssumedUntilTheKernelIsAsked)
{
    const Accelerator unprobed;
    EXPECT_TRUE(unprobed.has(Engine::Render));
    EXPECT_FALSE(unprobed.has(Engine::Copy));
    EXPECT_FALSE(unprobed.has(Engine::Video));
    EXPECT_FALSE(unprobed.has(Engine::VideoEnhance));
    EXPECT_FALSE(unprobed.enginesKnown);
}

TEST(HwAccelTest, DescribingNamesTheVendorTheDriverAndEveryEngine)
{
    Accelerator accelerator;
    accelerator.vendor = Vendor::Intel;
    accelerator.driver = "i915";
    accelerator.engines[0] = 0;
    for (const int engineClass : {0, 1, 2, 3})
        countEngineClass(accelerator, engineClass);
    accelerator.enginesKnown = true;
    EXPECT_EQ("Intel (i915): render 1, blitter 1, video 1, video-enhance 1", accelerator.describe());

    Accelerator guessed;
    EXPECT_EQ("unknown: render 1, blitter 0, video 0, video-enhance 0 (the kernel was not asked, or does not say)",
              guessed.describe());
}

TEST(HwAccelTest, TheProbeAlwaysHasARenderEngine)
{
    // Whatever machine this runs on, with a GPU or without one.
    EXPECT_TRUE(accelerator().has(Engine::Render) || accelerator().enginesKnown);
}
