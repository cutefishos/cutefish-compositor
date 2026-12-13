// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#ifndef CUTEFISH_SHELL_MENUBAR_COMPUTER_INFO_H_
#define CUTEFISH_SHELL_MENUBAR_COMPUTER_INFO_H_

#include <cstdint>
#include <string>
#include <vector>

// What "About This Computer" tells. Only the standard library, so the rules
// can be tested alone.
namespace cutefish::shell::about {

struct DiskInfo {
    // The model the disk reports ("Samsung SSD 850 EVO 500GB"); its kernel
    // name when it reports none.
    std::string name;
    // What Disk Utility calls the system's partition: the file system's
    // label, or the kernel's name for it ("sda2") when it has none.
    std::string partition;
    // Everything in use on the disk's mounted file systems, partitions other
    // than the system's included.
    uint64_t used = 0;
    // The disk itself, not the system partition.
    uint64_t total = 0;
    bool valid = false;
};

struct Mount {
    std::string majorMinor;
    std::string mountPoint;
    std::string fsType;
    std::string source;
};

// The os-release PRETTY_NAME, "Debian GNU/Linux 13 (trixie)".
std::string distroName();
std::string hostName();
// "Lenovo ThinkPad X250": the maker and the model the firmware names.
std::string computerModel();
// "Intel® Core™ i7-5600U", "AMD Ryzen 7 PRO 4750U", "Broadcom BCM2711 (Cortex-A72)".
std::string processorName();
// x86_64, arm64, i386.
std::string architecture();
uint64_t memoryBytes();
DiskInfo systemDisk();

// The rules, on raw strings.
std::string cleanProcessorName(std::string raw);
// The processor from the text of /proc/cpuinfo and the device tree's
// "compatible": its marketing name where the kernel gives one (x86, LoongArch,
// MIPS, Power), else the chip and its cores ("Rockchip RK3588 (Cortex-A76 +
// Cortex-A55)").
std::string describeProcessor(const std::string &cpuinfo, const std::string &compatible);
// The chip a device tree's "compatible" names; empty when it names none.
std::string socName(const std::string &compatible);
std::string tidyVendor(std::string vendor);
std::string composeModel(const std::string &vendor, const std::string &version, const std::string &family,
                         const std::string &product, const std::string &deviceTreeModel);
std::vector<Mount> parseMountInfo(const std::string &text);
// The name the system's partition goes by: the label in `byLabel` (what Disk
// Utility shows) whose link resolves to `rootDevice`, else the kernel's own
// name for it; empty when nothing is known.
std::string partitionLabel(const std::vector<std::pair<std::string, std::string>> &byLabel,
                           const std::string &rootDevice);
// "8 GB" from bytes in powers of 1024: what the memory is sold as.
std::string formatMemory(uint64_t bytes);
// "256 GB" in powers of 1000: what disks are sold as, and disk utilities show.
std::string formatDiskSize(uint64_t bytes);

} // namespace cutefish::shell::about

#endif // CUTEFISH_SHELL_MENUBAR_COMPUTER_INFO_H_
