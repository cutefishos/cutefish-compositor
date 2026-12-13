// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#include <gtest/gtest.h>

#include "shell/menubar/computer_info.h"

using namespace cutefish::shell::about;

TEST(ComputerInfoTest, ProcessorNameIsTheBrandAndTheModel)
{
    EXPECT_EQ(cleanProcessorName("Intel(R) Core(TM) i7-5600U CPU @ 2.60GHz"), "Intel\xC2\xAE Core\xE2\x84\xA2 i7-5600U");
    EXPECT_EQ(cleanProcessorName("Intel(R) Xeon(R) CPU E5-2680 v4 @ 2.40GHz"), "Intel\xC2\xAE Xeon\xC2\xAE E5-2680 v4");
    EXPECT_EQ(cleanProcessorName("11th Gen Intel(R) Core(TM) i7-1165G7 @ 2.80GHz"),
              "11th Gen Intel\xC2\xAE Core\xE2\x84\xA2 i7-1165G7");
    EXPECT_EQ(cleanProcessorName("AMD Ryzen 5 5600X 6-Core Processor"), "AMD Ryzen 5 5600X");
    EXPECT_EQ(cleanProcessorName("AMD Ryzen 7 PRO 4750U with Radeon Graphics"), "AMD Ryzen 7 PRO 4750U");
    EXPECT_EQ(cleanProcessorName("Intel(R) Celeron(R) N4020 CPU @ 1.10GHz"), "Intel\xC2\xAE Celeron\xC2\xAE N4020");
}

TEST(ComputerInfoTest, ModelNamesTheMachineAndItsMaker)
{
    EXPECT_EQ(composeModel("LENOVO", "ThinkPad X250", "ThinkPad X250", "20CLA0XXXX", ""), "Lenovo ThinkPad X250");
    EXPECT_EQ(composeModel("LENOVO", "Not Available", "ThinkPad X250", "20CLA0XXXX", ""), "Lenovo ThinkPad X250");
    EXPECT_EQ(composeModel("Dell Inc.", "", "Latitude", "Latitude E7450", ""), "Dell Latitude E7450");
    EXPECT_EQ(composeModel("HP", "", "", "HP EliteBook 840 G2", ""), "HP EliteBook 840 G2");
    EXPECT_EQ(composeModel("ASUSTeK COMPUTER INC.", "1.0", "X", "X555LD", ""), "ASUSTeK X555LD");
    EXPECT_EQ(composeModel("QEMU", "pc-q35-8.2", "", "Standard PC (Q35 + ICH9, 2009)", ""),
              "QEMU Standard PC (Q35 + ICH9, 2009)");
}

TEST(ComputerInfoTest, ModelFallsBackToTheDeviceTreeWhenTheFirmwareNamesNothing)
{
    EXPECT_EQ(composeModel("To Be Filled By O.E.M.", "", "", "To be filled by O.E.M.", "Raspberry Pi 4 Model B"),
              "Raspberry Pi 4 Model B");
    EXPECT_EQ(composeModel("", "", "", "", ""), "");
}

TEST(ComputerInfoTest, SizesAreWrittenTheWayTheyAreSold)
{
    EXPECT_EQ(formatMemory(uint64_t(7.7 * 1073741824)), "8 GB");
    EXPECT_EQ(formatMemory(512ull << 20), "512 MB");
    EXPECT_EQ(formatMemory(uint64_t(3.2 * 1099511627776)), "3.2 TB");
    EXPECT_EQ(formatDiskSize(500107862016ull), "500 GB");
    EXPECT_EQ(formatDiskSize(57300000000ull), "57.3 GB");
    EXPECT_EQ(formatDiskSize(1000204886016ull), "1 TB");
    EXPECT_EQ(formatDiskSize(256060514304ull), "256 GB");
}

TEST(ComputerInfoTest, MountInfoGivesTheDeviceAndTheSource)
{
    const auto mounts = parseMountInfo(
            "22 1 8:2 / / rw,relatime shared:1 - ext4 /dev/sda2 rw\n"
            "40 22 0:35 /@home /home rw - btrfs /dev/nvme0n1p3 rw\n"
            "41 22 8:1 / /mnt/My\\040Disk rw master:3 - vfat /dev/sda1 rw\n");
    ASSERT_EQ(mounts.size(), 3u);
    EXPECT_EQ(mounts[0].source, "/dev/sda2");
    EXPECT_EQ(mounts[0].mountPoint, "/");
    EXPECT_EQ(mounts[1].majorMinor, "0:35");
    EXPECT_EQ(mounts[2].mountPoint, "/mnt/My Disk");
}
