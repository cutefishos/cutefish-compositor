// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#include "shell/menubar/computer_info.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <vector>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace cutefish::shell::about {

namespace fs = std::filesystem;

static std::string lowercase(std::string value)
{
    for (char &c : value)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

static std::string trimmed(const std::string &value)
{
    const size_t begin = value.find_first_not_of(std::string(" \t\r\n\0", 5));
    if (begin == std::string::npos)
        return {};
    const size_t end = value.find_last_not_of(std::string(" \t\r\n\0", 5));
    return value.substr(begin, end - begin + 1);
}

static std::string collapsed(const std::string &value)
{
    std::string result;
    bool space = false;
    for (char c : value) {
        if (c == ' ' || c == '\t') {
            space = !result.empty();
            continue;
        }
        if (space)
            result += ' ';
        space = false;
        result += c;
    }
    return result;
}

static std::string readText(const std::string &path)
{
    std::ifstream file(path);
    if (!file)
        return {};
    std::stringstream stream;
    stream << file.rdbuf();
    return trimmed(stream.str());
}

static void replaceAll(std::string &text, const std::string &from, const std::string &to)
{
    for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
        text.replace(at, from.size(), to);
}

static std::string unquoted(std::string value)
{
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
        value = value.substr(1, value.size() - 2);
    std::string result;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 1 < value.size())
            ++i;
        result += value[i];
    }
    return result;
}

std::string distroName()
{
    for (const char *path : {"/etc/os-release", "/usr/lib/os-release"}) {
        std::ifstream file(path);
        if (!file)
            continue;
        std::string line;
        while (std::getline(file, line)) {
            if (line.starts_with("PRETTY_NAME="))
                return unquoted(line.substr(12));
        }
        break;
    }
    utsname system;
    return uname(&system) == 0 ? std::string(system.sysname) + " " + system.release : std::string();
}

std::string hostName()
{
    char name[HOST_NAME_MAX + 1] = {};
    if (gethostname(name, sizeof(name) - 1) == 0 && name[0])
        return name;
    return trimmed(readText("/etc/hostname"));
}

// Firmware vendors leave these in fields they never filled in.
static bool isPlaceholder(const std::string &value)
{
    static const char *const placeholders[] = {
        "", "to be filled by o.e.m.", "to be filled by o.e.m", "system product name", "system manufacturer",
        "system version", "default string", "not applicable", "not specified", "not available", "o.e.m.",
        "none", "unknown", "invalid", "default", "type1productconfigid", "0123456789", "n/a",
    };
    const std::string lowered = lowercase(trimmed(value));
    return std::any_of(std::begin(placeholders), std::end(placeholders),
                       [&](const char *placeholder) { return lowered == placeholder; });
}

std::string tidyVendor(std::string vendor)
{
    vendor = collapsed(trimmed(vendor));
    static const char *const suffixes[] = {" co., ltd.", " co.,ltd.", " co., ltd", " corporation", " incorporated",
                                           " computer inc.", " computer inc", " inc.", " inc", " corp.", " corp",
                                           " ltd.", " ltd", " limited", " computer", " electronics"};
    for (bool again = true; again;) {
        again = false;
        for (const char *suffix : suffixes) {
            const std::string tail = suffix;
            if (vendor.size() > tail.size() && lowercase(vendor.substr(vendor.size() - tail.size())) == tail) {
                vendor.erase(vendor.size() - tail.size());
                while (!vendor.empty() && (vendor.back() == ',' || vendor.back() == ' '))
                    vendor.pop_back();
                again = true;
            }
        }
    }
    // "LENOVO" is a name; "HP", "MSI" and "QEMU" stay as written.
    const bool allUpper = std::none_of(vendor.begin(), vendor.end(),
                                       [](char c) { return std::islower(static_cast<unsigned char>(c)); });
    if (allUpper && vendor.size() > 4) {
        for (size_t i = 0; i < vendor.size(); ++i) {
            const bool wordStart = i == 0 || vendor[i - 1] == ' ';
            vendor[i] = char(wordStart ? std::toupper(static_cast<unsigned char>(vendor[i]))
                                       : std::tolower(static_cast<unsigned char>(vendor[i])));
        }
    }
    return vendor;
}

std::string composeModel(const std::string &vendorRaw, const std::string &version, const std::string &family,
                         const std::string &product, const std::string &deviceTreeModel)
{
    const std::string vendor = isPlaceholder(vendorRaw) ? std::string() : tidyVendor(vendorRaw);
    // Lenovo names the machine ("ThinkPad X250") in the version and codes the
    // product ("20CLA0XXXX"); the others name it in the product.
    const bool lenovo = lowercase(vendor) == "lenovo";
    const std::string *order[3];
    order[0] = lenovo ? &version : &product;
    order[1] = &family;
    order[2] = lenovo ? &product : &version;
    std::string model;
    for (const std::string *candidate : order) {
        const std::string value = collapsed(trimmed(*candidate));
        if (!isPlaceholder(value)) {
            model = value;
            break;
        }
    }
    if (model.empty())
        return isPlaceholder(deviceTreeModel) ? std::string() : collapsed(trimmed(deviceTreeModel));
    if (vendor.empty())
        return model;
    const std::string word = lowercase(vendor.substr(0, vendor.find(' ')));
    const std::string loweredModel = lowercase(model);
    if (loweredModel.starts_with(word) && (loweredModel.size() == word.size() || loweredModel[word.size()] == ' '))
        return model;
    return vendor + " " + model;
}

std::string computerModel()
{
    const std::string dmi = "/sys/class/dmi/id/";
    return composeModel(readText(dmi + "sys_vendor"), readText(dmi + "product_version"),
                        readText(dmi + "product_family"), readText(dmi + "product_name"),
                        readText("/sys/firmware/devicetree/base/model"));
}

// "6-Core", "Quad-Core", "32-core": the word AMD and Hygon append to the model.
static bool isCoreCountWord(const std::string &word)
{
    return lowercase(word).find("-core") != std::string::npos;
}

// The kernel prints "AMD Ryzen 7 5800X" and "Intel Core i7"; the makers write
// "AMD Ryzen\xE2\x84\xA2 7 5800X" and "Intel\xC2\xAE Core\xE2\x84\xA2 i7" (their trademark pages, and
// what the boxes say). Intel's own marks come from the kernel as "(R)" and
// "(TM)" already; the brand words that lack one get theirs.
static std::string withTrademarks(std::vector<std::string> tokens)
{
    static const char *const kTm = "\xE2\x84\xA2";
    static const char *const kReg = "\xC2\xAE";
    static const struct {
        const char *maker;
        const char *brand;
        const char *mark;
    } brands[] = {
        {"AMD", "Ryzen", kTm},     {"AMD", "EPYC", kTm},    {"AMD", "Threadripper", kTm},
        {"AMD", "Athlon", kTm},    {"AMD", "Sempron", kTm}, {"AMD", "Opteron", kTm},
        {"AMD", "Phenom", kTm},    {"AMD", "Duron", kTm},   {"Intel", "Core", kTm},
        {"Intel", "Xeon", kReg},   {"Intel", "Pentium", kReg}, {"Intel", "Celeron", kReg},
        {"Intel", "Atom", kTm},    {"Intel", "Itanium", kReg},
    };
    std::set<std::string> makers;
    for (std::string &token : tokens) {
        if (token == "AMD" || token == "Intel")
            makers.insert(token);
        // "Intel" alone is "Intel\xC2\xAE".
        if (token == "Intel")
            token += kReg;
        if (token.rfind("Intel", 0) == 0)
            makers.insert("Intel");
    }
    for (std::string &token : tokens) {
        for (const auto &brand : brands) {
            if (token == brand.brand && makers.count(brand.maker))
                token += brand.mark;
        }
    }
    // Intel's "N100" and "N305" are named "Intel\xC2\xAE Processor N100".
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
        const std::string &next = tokens[i + 1];
        if (tokens[i] == std::string("Intel") + kReg && next.size() > 1 && next[0] == 'N' &&
            std::all_of(next.begin() + 1, next.end(), [](unsigned char c) { return std::isdigit(c); }))
            tokens.insert(tokens.begin() + i + 1, "Processor");
    }
    std::string result;
    for (const std::string &token : tokens)
        result += (result.empty() ? "" : " ") + token;
    return result;
}

std::string cleanProcessorName(std::string raw)
{
    raw = trimmed(raw);
    replaceAll(raw, "(R)", "\xC2\xAE");
    replaceAll(raw, "(r)", "\xC2\xAE");
    replaceAll(raw, "(TM)", "\xE2\x84\xA2");
    replaceAll(raw, "(tm)", "\xE2\x84\xA2");
    // "... CPU @ 2.60GHz", a bare "@ 2.60GHz" and Zhaoxin's "KX-6640MA@2.2GHz"
    // all end at the "@".
    if (const size_t at = raw.find('@'); at != std::string::npos)
        raw.erase(at);
    // AMD's "with Radeon Graphics" and "w/ Radeon 890M": the graphics are
    // not the processor.
    const std::string lowered = lowercase(raw);
    size_t cut = std::string::npos;
    for (const char *graphics : {" with ", " w/ "}) {
        if (const size_t at = lowered.find(graphics); at != std::string::npos)
            cut = std::min(cut, at);
    }
    if (cut != std::string::npos)
        raw.erase(cut);
    // "Intel® Xeon® CPU E5-2680 v4", "AMD Ryzen 5 5600X 6-Core Processor",
    // "Genuine Intel® CPU 0000": the words between the brand and the model,
    // and after it, say nothing.
    std::vector<std::string> tokens;
    std::istringstream words(raw);
    std::string word;
    while (words >> word) {
        const std::string lower = lowercase(word);
        if (lower == "cpu" || lower == "processor" || lower == "genuine" || lower == "authentic" ||
            isCoreCountWord(word) || word.find_first_not_of('0') == std::string::npos)
            continue;
        tokens.push_back(word);
    }
    return collapsed(withTrademarks(tokens));
}

// ---- Processors that are not x86: what /proc/cpuinfo gives is the
// implementer and the part of each core, and the board's device tree names the
// chip. ----

struct ArmCore {
    unsigned implementer;
    unsigned part;
    const char *name;
};

// From the ids the kernel prints (util-linux's lscpu, GCC's aarch64-cores.def,
// Arm's documentation).
static const ArmCore kArmCores[] = {
    {0x41, 0xb02, "ARM11 MPCore"}, {0x41, 0xb36, "ARM1136"},      {0x41, 0xb56, "ARM1156"},
    {0x41, 0xb76, "ARM1176"},      {0x41, 0xc05, "Cortex-A5"},    {0x41, 0xc07, "Cortex-A7"},
    {0x41, 0xc08, "Cortex-A8"},    {0x41, 0xc09, "Cortex-A9"},    {0x41, 0xc0d, "Cortex-A12"},
    {0x41, 0xc0e, "Cortex-A17"},   {0x41, 0xc0f, "Cortex-A15"},   {0x41, 0xd01, "Cortex-A32"},
    {0x41, 0xd02, "Cortex-A34"},   {0x41, 0xd03, "Cortex-A53"},   {0x41, 0xd04, "Cortex-A35"},
    {0x41, 0xd05, "Cortex-A55"},   {0x41, 0xd06, "Cortex-A65"},   {0x41, 0xd07, "Cortex-A57"},
    {0x41, 0xd08, "Cortex-A72"},   {0x41, 0xd09, "Cortex-A73"},   {0x41, 0xd0a, "Cortex-A75"},
    {0x41, 0xd0b, "Cortex-A76"},   {0x41, 0xd0c, "Neoverse N1"},  {0x41, 0xd0d, "Cortex-A77"},
    {0x41, 0xd0e, "Cortex-A76AE"}, {0x41, 0xd40, "Neoverse V1"},  {0x41, 0xd41, "Cortex-A78"},
    {0x41, 0xd42, "Cortex-A78AE"}, {0x41, 0xd43, "Cortex-A65AE"}, {0x41, 0xd44, "Cortex-X1"},
    {0x41, 0xd46, "Cortex-A510"},  {0x41, 0xd47, "Cortex-A710"},  {0x41, 0xd48, "Cortex-X2"},
    {0x41, 0xd49, "Neoverse N2"},  {0x41, 0xd4a, "Neoverse E1"},  {0x41, 0xd4b, "Cortex-A78C"},
    {0x41, 0xd4c, "Cortex-X1C"},   {0x41, 0xd4d, "Cortex-A715"},  {0x41, 0xd4e, "Cortex-X3"},
    {0x41, 0xd4f, "Neoverse V2"},  {0x41, 0xd80, "Cortex-A520"},  {0x41, 0xd81, "Cortex-A720"},
    {0x41, 0xd82, "Cortex-X4"},    {0x41, 0xd84, "Neoverse V3"},  {0x41, 0xd85, "Cortex-X925"},
    {0x41, 0xd87, "Cortex-A725"},  {0x41, 0xd8e, "Neoverse N3"},
    {0x42, 0x0f, "Brahma B15"},    {0x42, 0x100, "Brahma B53"},   {0x42, 0x516, "Vulcan"},
    {0x43, 0x0a0, "ThunderX"},     {0x43, 0x0a1, "ThunderX 88XX"}, {0x43, 0x0a2, "ThunderX 81XX"},
    {0x43, 0x0a3, "ThunderX 83XX"}, {0x43, 0x0af, "ThunderX2 99xx"},
    {0x46, 0x001, "A64FX"},
    {0x48, 0xd01, "Kunpeng 920 (TaiShan v110)"},
    {0x4e, 0x000, "Denver"},       {0x4e, 0x003, "Denver 2"},     {0x4e, 0x004, "Carmel"},
    {0x50, 0x000, "X-Gene"},
    {0x51, 0x00f, "Scorpion"},     {0x51, 0x02d, "Scorpion"},     {0x51, 0x04d, "Krait"},
    {0x51, 0x06f, "Krait"},        {0x51, 0x201, "Kryo"},         {0x51, 0x205, "Kryo"},
    {0x51, 0x211, "Kryo"},         {0x51, 0x800, "Kryo 260 Gold"}, {0x51, 0x801, "Kryo 260 Silver"},
    {0x51, 0x802, "Kryo 385 Gold"}, {0x51, 0x803, "Kryo 385 Silver"}, {0x51, 0x804, "Kryo 485 Gold"},
    {0x51, 0x805, "Kryo 485 Silver"}, {0x51, 0xc00, "Falkor"},    {0x51, 0xc01, "Saphira"},
    {0x51, 0x001, "Oryon"},
    {0x53, 0x001, "Exynos M1"},
    {0x56, 0x131, "Feroceon 88FR131"}, {0x56, 0x581, "PJ4"},      {0x56, 0x584, "PJ4B-MP"},
    {0x6d, 0xd49, "Azure Cobalt 100"},
    {0x70, 0x660, "FTC660"},       {0x70, 0x661, "FTC661"},       {0x70, 0x662, "FTC662"},
    {0x70, 0x663, "FTC663"},
    {0xc0, 0xac3, "Ampere-1"},     {0xc0, 0xac4, "Ampere-1A"},
};

static const char *armVendor(unsigned implementer)
{
    switch (implementer) {
    case 0x41: return "Arm";
    case 0x42: return "Broadcom";
    case 0x43: return "Cavium";
    case 0x46: return "Fujitsu";
    case 0x48: return "HiSilicon";
    case 0x4e: return "NVIDIA";
    case 0x50: return "Applied Micro";
    case 0x51: return "Qualcomm";
    case 0x53: return "Samsung";
    case 0x56: return "Marvell";
    case 0x61: return "Apple";
    case 0x69: return "Intel";
    case 0x6d: return "Microsoft";
    case 0x70: return "Phytium";
    case 0xc0: return "Ampere";
    default: return nullptr;
    }
}

static const char *armCoreName(unsigned implementer, unsigned part)
{
    for (const ArmCore &core : kArmCores) {
        if (core.implementer == implementer && core.part == part)
            return core.name;
    }
    return nullptr;
}

struct SocVendor {
    const char *prefix; // what the device tree puts before the comma
    const char *name;
};

static const SocVendor kSocVendors[] = {
    {"allwinner", "Allwinner"}, {"amlogic", "Amlogic"},   {"apple", "Apple"},       {"brcm", "Broadcom"},
    {"fsl", "NXP"},             {"nxp", "NXP"},           {"hisilicon", "HiSilicon"}, {"mediatek", "MediaTek"},
    {"nvidia", "NVIDIA"},       {"qcom", "Qualcomm"},     {"renesas", "Renesas"},   {"rockchip", "Rockchip"},
    {"samsung", "Samsung"},     {"sifive", "SiFive"},     {"sophgo", "Sophgo"},     {"spacemit", "SpacemiT"},
    {"starfive", "StarFive"},   {"thead", "T-Head"},      {"ti", "TI"},             {"xlnx", "AMD Xilinx"},
    {"marvell", "Marvell"},     {"socionext", "Socionext"}, {"st", "STMicroelectronics"}, {"nuvoton", "Nuvoton"},
    {"intel", "Intel"},         {"canaan", "Canaan"},     {"phytium", "Phytium"},   {"loongson", "Loongson"},
};

static std::string uppercase(std::string value)
{
    for (char &c : value)
        c = char(std::toupper(static_cast<unsigned char>(c)));
    return value;
}

// "apple,t8103" is the M1 and "apple,t6000" the M1 Pro: Apple's chips go by
// marketing names the device tree does not carry.
static const char *appleChip(const std::string &id)
{
    static const struct { const char *id; const char *name; } chips[] = {
        {"t8103", "M1"}, {"t6000", "M1 Pro"}, {"t6001", "M1 Max"}, {"t6002", "M1 Ultra"},
        {"t8112", "M2"}, {"t6020", "M2 Pro"}, {"t6021", "M2 Max"}, {"t6022", "M2 Ultra"},
    };
    for (const auto &chip : chips) {
        if (id == chip.id)
            return chip.name;
    }
    return nullptr;
}

// The chip of a "vendor,chip" device-tree entry as it is written on the
// package; empty when the vendor is not a chip maker.
static std::string chipName(const std::string &entry)
{
    const size_t comma = entry.find(',');
    if (comma == std::string::npos)
        return {};
    const std::string prefix = lowercase(entry.substr(0, comma));
    std::string chip = lowercase(entry.substr(comma + 1));
    const SocVendor *vendor = nullptr;
    for (const SocVendor &candidate : kSocVendors) {
        if (prefix == candidate.prefix)
            vendor = &candidate;
    }
    if (!vendor || chip.empty() || !std::any_of(chip.begin(), chip.end(), [](char c) { return std::isdigit(c); }))
        return {};
    const std::string maker = vendor->name;
    if (maker == "Apple") {
        const char *marketing = appleChip(chip);
        return marketing ? "Apple " + std::string(marketing) : std::string();
    }
    // "sun50i-h6" is the Allwinner H6; "meson-g12b" the Amlogic G12B.
    if (maker == "Allwinner" && chip.starts_with("sun")) {
        if (const size_t dash = chip.find("i-"); dash != std::string::npos)
            chip = chip.substr(dash + 2);
    }
    if (maker == "Amlogic" && chip.starts_with("meson-"))
        chip = chip.substr(6);
    if (maker == "NXP") {
        // "imx8mq": NXP writes i.MX 8M Quad as i.MX8MQ.
        if (chip.starts_with("imx"))
            return maker + " i.MX" + uppercase(chip.substr(3));
        return {};
    }
    if (maker == "NVIDIA" && chip.starts_with("tegra"))
        return maker + " Tegra" + chip.substr(5);
    if (maker == "Samsung" && chip.starts_with("exynos"))
        return maker + " Exynos " + chip.substr(6);
    // Qualcomm's "sdm845" is sold as the Snapdragon 845.
    if (maker == "Qualcomm" && chip.starts_with("sdm") && chip.size() > 3 && std::isdigit(static_cast<unsigned char>(chip[3])))
        return "Qualcomm Snapdragon\xC2\xAE " + chip.substr(3);
    return maker + " " + uppercase(chip);
}

// The chip named by a device tree's "compatible" (entries separated by NULs,
// the most specific first and the chip's last) or by a RISC-V "uarch" line.
std::string socName(const std::string &compatible)
{
    std::vector<std::string> entries;
    std::string current;
    for (char c : compatible) {
        if (c == '\0' || c == '\n') {
            if (!current.empty())
                entries.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty())
        entries.push_back(current);
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (std::string name = chipName(*it); !name.empty())
            return name;
    }
    return {};
}

std::string describeProcessor(const std::string &cpuinfo, const std::string &compatible)
{
    std::string modelName, cpuModel, cpuField, hardware, uarch;
    std::vector<std::pair<unsigned, unsigned>> cores; // implementer, part, per core
    unsigned implementer = 0;
    bool haveImplementer = false;

    std::istringstream stream(cpuinfo);
    std::string line;
    while (std::getline(stream, line)) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        const std::string key = lowercase(trimmed(line.substr(0, colon)));
        const std::string value = trimmed(line.substr(colon + 1));
        if (value.empty())
            continue;
        if (key == "model name" && modelName.empty())
            modelName = value;
        else if (key == "cpu model" && cpuModel.empty())
            cpuModel = value;
        else if (key == "cpu" && cpuField.empty())
            cpuField = value;
        else if (key == "hardware" && hardware.empty())
            hardware = value;
        else if (key == "uarch" && uarch.empty())
            uarch = value;
        else if (key == "cpu implementer") {
            implementer = unsigned(std::strtoul(value.c_str(), nullptr, 0));
            haveImplementer = true;
        } else if (key == "cpu part" && haveImplementer) {
            cores.emplace_back(implementer, unsigned(std::strtoul(value.c_str(), nullptr, 0)));
        }
    }

    // x86, LoongArch ("Model Name : Loongson-3A5000") and the others that
    // name their model.
    if (!modelName.empty() && lowercase(modelName) != "unknown")
        return cleanProcessorName(modelName);
    // MIPS: "ICT Loongson-3 V0.9 FPU V0.1"; Power: "POWER9 (architected), altivec supported".
    if (!cpuModel.empty())
        return collapsed(cpuModel);
    if (!cpuField.empty()) {
        std::string name = cpuField;
        if (const size_t cut = name.find_first_of(",("); cut != std::string::npos)
            name = trimmed(name.substr(0, cut));
        return name;
    }

    const std::string soc = socName(compatible);
    if (haveImplementer) {
        // The cores, the biggest first (they come last on big.LITTLE
        // machines): "Cortex-A76 + Cortex-A55".
        std::vector<std::string> names;
        for (auto it = cores.rbegin(); it != cores.rend(); ++it) {
            const char *known = armCoreName(it->first, it->second);
            if (!known)
                continue;
            std::string name = known;
            if (soc.empty()) {
                // Alone, a core wants its maker: "Arm Cortex-A72".
                if (const char *vendor = armVendor(it->first); vendor && name.rfind(vendor, 0) != 0)
                    name = std::string(vendor) + " " + name;
            }
            if (std::find(names.begin(), names.end(), name) == names.end())
                names.push_back(name);
        }
        std::string cores;
        for (const std::string &name : names)
            cores += (cores.empty() ? "" : " + ") + name;
        if (!soc.empty()) {
            // Apple's own cores say nothing the chip's name does not.
            if (soc.rfind("Apple", 0) == 0 || cores.empty())
                return soc;
            return soc + " (" + cores + ")";
        }
        if (!cores.empty())
            return cores;
    }
    if (!soc.empty())
        return soc;
    // RISC-V: "sifive,u74-mc".
    if (!uarch.empty()) {
        if (std::string name = chipName(uarch); !name.empty())
            return name;
    }
    // Arm 32-bit kernels: "Hardware : BCM2835".
    if (!hardware.empty())
        return hardware;
    return {};
}

std::string processorName()
{
    std::string compatible = readText("/proc/device-tree/compatible");
    if (compatible.empty())
        compatible = readText("/sys/firmware/devicetree/base/compatible");
    return describeProcessor(readText("/proc/cpuinfo"), compatible);
}

std::string architecture()
{
    utsname system;
    if (uname(&system) != 0)
        return {};
    const std::string machine = system.machine;
    if (machine == "aarch64")
        return "arm64";
    if (machine == "i486" || machine == "i586" || machine == "i686")
        return "i386";
    return machine;
}

uint64_t memoryBytes()
{
    struct sysinfo info;
    if (sysinfo(&info) != 0)
        return 0;
    return uint64_t(info.totalram) * info.mem_unit;
}

static std::string trimZeros(std::string number)
{
    if (number.find('.') != std::string::npos) {
        while (number.back() == '0')
            number.pop_back();
        if (number.back() == '.')
            number.pop_back();
    }
    return number;
}

static std::string withUnit(double value, int decimals, const char *unit)
{
    char number[32];
    snprintf(number, sizeof(number), "%.*f", decimals, value);
    return trimZeros(number) + " " + unit;
}

std::string formatMemory(uint64_t bytes)
{
    const double mib = double(bytes) / (1024.0 * 1024.0);
    if (mib < 1024)
        return withUnit(std::round(mib), 0, "MB");
    const double gib = mib / 1024.0;
    if (gib < 1024)
        // The kernel keeps some of what is installed: 7.7 of 8 GB is 8 GB.
        return withUnit(std::round(gib), 0, "GB");
    return withUnit(gib / 1024.0, 1, "TB");
}

std::string formatDiskSize(uint64_t bytes)
{
    static const char *const units[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    double value = double(bytes);
    int unit = 0;
    while (value >= 1000 && unit < 5) {
        value /= 1000;
        ++unit;
    }
    return withUnit(value, value >= 100 || unit == 0 ? 0 : 1, units[unit]);
}

std::vector<Mount> parseMountInfo(const std::string &text)
{
    std::vector<Mount> mounts;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        // "36 35 98:0 /root /mnt rw,noatime master:1 - ext3 /dev/root rw": the
        // optional fields end at " - ".
        const size_t dash = line.find(" - ");
        if (dash == std::string::npos)
            continue;
        std::istringstream head(line.substr(0, dash));
        std::string id, parent, majorMinor, root, mountPoint;
        if (!(head >> id >> parent >> majorMinor >> root >> mountPoint))
            continue;
        std::istringstream tail(line.substr(dash + 3));
        Mount mount;
        if (!(tail >> mount.fsType >> mount.source))
            continue;
        mount.majorMinor = majorMinor;
        // Spaces in a path are written as \040.
        for (size_t at = mountPoint.find("\\040"); at != std::string::npos; at = mountPoint.find("\\040", at + 1))
            mountPoint.replace(at, 4, " ");
        mount.mountPoint = mountPoint;
        mounts.push_back(std::move(mount));
    }
    return mounts;
}

// The /sys/class/block entry a mount lives on.
static fs::path blockEntry(const Mount &mount)
{
    std::error_code error;
    if (mount.source.starts_with("/dev/")) {
        const fs::path real = fs::canonical(mount.source, error);
        if (!error) {
            const fs::path entry = fs::path("/sys/class/block") / real.filename();
            if (fs::exists(entry, error))
                return fs::canonical(entry, error);
        }
    }
    // btrfs and the like give a device of their own, and no /dev source.
    const fs::path entry = fs::path("/sys/dev/block") / mount.majorMinor;
    if (fs::exists(entry, error))
        return fs::canonical(entry, error);
    return {};
}

// The disk a block entry stands on: the parent of a partition, the first
// device under a mapped one (LVM, LUKS).
static std::string diskOf(fs::path entry, int depth = 0)
{
    std::error_code error;
    if (entry.empty() || depth > 6)
        return {};
    if (fs::exists(entry / "partition", error))
        return entry.parent_path().filename().string();
    const fs::path slaves = entry / "slaves";
    if (fs::is_directory(slaves, error)) {
        std::vector<std::string> names;
        for (const auto &slave : fs::directory_iterator(slaves, error))
            names.push_back(slave.path().filename().string());
        std::sort(names.begin(), names.end());
        for (const std::string &name : names) {
            const fs::path next = fs::path("/sys/class/block") / name;
            if (fs::exists(next, error)) {
                const std::string disk = diskOf(fs::canonical(next, error), depth + 1);
                if (!disk.empty())
                    return disk;
            }
        }
    }
    return entry.filename().string();
}

static uint64_t usedOn(const std::string &mountPoint)
{
    struct statvfs stats;
    if (statvfs(mountPoint.c_str(), &stats) != 0)
        return 0;
    return uint64_t(stats.f_blocks - stats.f_bfree) * stats.f_frsize;
}

std::string partitionLabel(const std::vector<std::pair<std::string, std::string>> &byLabel,
                           const std::string &rootDevice)
{
    if (rootDevice.empty())
        return {};
    for (const auto &[label, target] : byLabel) {
        if (target == rootDevice)
            return label;
        // The same device reached another way: "/dev/sda2" against the bare
        // kernel name, "/dev/mapper/vol-root" against "/dev/dm-0".
        if (!target.empty() && fs::path(target).filename() == fs::path(rootDevice).filename())
            return label;
    }
    // No label names it: the kernel's own name for the partition.
    return fs::path(rootDevice).filename().string();
}

DiskInfo systemDisk()
{
    DiskInfo info;
    std::ifstream file("/proc/self/mountinfo");
    std::stringstream buffer;
    buffer << file.rdbuf();
    const std::vector<Mount> mounts = parseMountInfo(buffer.str());

    const Mount *root = nullptr;
    for (const Mount &mount : mounts) {
        if (mount.mountPoint == "/")
            root = &mount;
    }
    if (!root)
        return info;
    const fs::path rootEntry = blockEntry(*root);
    const std::string disk = diskOf(rootEntry);
    if (disk.empty() || disk.starts_with("loop") || disk.starts_with("zram") || disk.starts_with("ram"))
        return info;

    // What Disk Utility calls the partition's name: the file system's label,
    // the /dev/disk/by-label links the kernel keeps; the kernel's own name
    // for the partition when it has none. A root without a /dev source
    // (btrfs subvolumes and the like) goes by its block entry.
    std::string rootDevice;
    std::error_code error;
    if (root->source.starts_with("/dev/")) {
        const fs::path real = fs::canonical(root->source, error);
        if (!error)
            rootDevice = real.string();
    }
    if (rootDevice.empty() && !rootEntry.empty())
        rootDevice = rootEntry.filename().string();
    std::vector<std::pair<std::string, std::string>> byLabel;
    if (fs::is_directory("/dev/disk/by-label", error)) {
        for (const auto &link : fs::directory_iterator("/dev/disk/by-label", error)) {
            const fs::path target = fs::canonical(link.path(), error);
            if (!error)
                byLabel.emplace_back(link.path().filename().string(), target.string());
        }
    }
    info.partition = partitionLabel(byLabel, rootDevice);

    // Each partition once, however many places it is mounted at.
    std::set<std::string> counted;
    for (const Mount &mount : mounts) {
        const fs::path entry = blockEntry(mount);
        if (entry.empty() || diskOf(entry) != disk || !counted.insert(entry.string()).second)
            continue;
        info.used += usedOn(mount.mountPoint);
    }

    const fs::path base = fs::path("/sys/block") / disk;
    uint64_t sectors = 0;
    try {
        sectors = std::stoull(readText((base / "size").string()));
    } catch (...) {
    }
    info.total = sectors * 512;
    if (info.total == 0) {
        struct statvfs stats;
        if (statvfs("/", &stats) == 0)
            info.total = uint64_t(stats.f_blocks) * stats.f_frsize;
    }
    for (const char *file : {"device/model", "device/name"}) {
        info.name = collapsed(readText((base / file).string()));
        if (!info.name.empty())
            break;
    }
    if (info.name.empty())
        info.name = disk;
    info.valid = true;
    return info;
}

} // namespace cutefish::shell::about
