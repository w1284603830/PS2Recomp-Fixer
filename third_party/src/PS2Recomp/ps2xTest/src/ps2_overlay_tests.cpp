// Run-time code overlay registry (ps2_overlays.h), its PS2Runtime dispatch, and ps2_recomp's [overlay] output.
// Every address here is synthetic test data, not taken from any game.
#include "MiniTest.h"
#include "ps2_overlays.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "Kernel/Stubs/SIF.h"
#include "runtime/ee_scheduler.h"
#include "ps2recomp/config_manager.h"
#include "ps2recomp/ps2_recompiler.h"
#include "ps2recomp/types.h"

#include <elfio/elfio.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ps2recomp;

namespace ps2_syscalls
{
    bool findEeRpcServer(uint8_t *rdram, uint32_t sid, uint32_t &server, uint32_t &buff, uint32_t &cbuff);
}

namespace
{
    constexpr uint32_t kBase = 0x00400000u;

    void overlayFnA(uint8_t *, R5900Context *, PS2Runtime *) {}
    void overlayFnB(uint8_t *, R5900Context *, PS2Runtime *) {}
    void overlayFnC(uint8_t *, R5900Context *, PS2Runtime *) {}
    void mainFn(uint8_t *, R5900Context *, PS2Runtime *) {}

    const uint8_t kSigA[] = {'O', 'V', 'L', 'A'};
    const uint8_t kSigB[] = {'O', 'V', 'L', 'B'};
    const ps2_overlays::Entry kEntriesA[] = {{kBase + 0x10u, &overlayFnA}, {kBase + 0x40u, &overlayFnA}};
    const ps2_overlays::Entry kEntriesB[] = {{kBase + 0x10u, &overlayFnB}};

    ps2_overlays::Image makeImage(const char *name, uint32_t loadAddress, uint32_t size, const uint8_t *signature,
                                  uint32_t signatureSize, const ps2_overlays::Entry *entries, uint32_t count,
                                  uint32_t signatureOffset = 0u)
    {
        ps2_overlays::Image image;
        image.name = name;
        image.loadAddress = loadAddress;
        image.imageSize = size;
        image.signatureOffset = signatureOffset;
        image.signature = signature;
        image.signatureSize = signatureSize;
        image.entries = entries;
        image.entryCount = count;
        return image;
    }

    void place(std::vector<uint8_t> &ram, uint32_t address, const uint8_t *bytes, size_t size)
    {
        std::memcpy(ram.data() + address, bytes, size);
    }

    // Passive catalog entry: must stay inactive until a test calls installCatalog().
    const uint8_t kCatalogSig[] = {'C', 'A', 'T', '0'};
    const ps2_overlays::Entry kCatalogEntries[] = {{0x00500000u + 0x20u, &overlayFnC}};
    const ps2_overlays::Image kCatalogImage = {
        "test_catalog_image", 0x00500000u, 0x100u, 0u, kCatalogSig, 4u, kCatalogEntries, 1u};
    const ps2_overlays::CatalogRegistrar g_testCatalog(kCatalogImage);

    std::string readText(const std::filesystem::path &path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    std::filesystem::path uniqueTempDir(const std::string &stem)
    {
        const auto suffix = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / (stem + "-" + suffix);
        std::filesystem::create_directories(dir);
        return dir;
    }

    void putWord(std::vector<char> &image, size_t offset, uint32_t word)
    {
        std::memcpy(image.data() + offset, &word, sizeof(word));
    }

    // 16-byte header (8-byte signature "TESTOVL1" + padding), then code at load + 0x10:
    //   0x10 A: addiu sp,-16 / sw ra / jal B / nop / jal 0x100000 (main ELF) / nop / lw ra / jr ra / addiu sp,16
    //   0x34    nop padding
    //   0x38 B: jr ra / addiu v0, zero, 7
    std::vector<char> makeRawOverlayImage()
    {
        std::vector<char> image(0x40u, 0);
        std::memcpy(image.data(), "TESTOVL1", 8u);
        putWord(image, 0x10u, 0x27BDFFF0u);
        putWord(image, 0x14u, 0xAFBF0000u);
        putWord(image, 0x18u, 0x0C000000u | ((kBase + 0x38u) >> 2));
        putWord(image, 0x1Cu, 0x00000000u);
        putWord(image, 0x20u, 0x0C000000u | (0x00100000u >> 2));
        putWord(image, 0x24u, 0x00000000u);
        putWord(image, 0x28u, 0x8FBF0000u);
        putWord(image, 0x2Cu, 0x03E00008u);
        putWord(image, 0x30u, 0x27BD0010u);
        putWord(image, 0x34u, 0x00000000u);
        putWord(image, 0x38u, 0x03E00008u);
        putWord(image, 0x3Cu, 0x24020007u);
        return image;
    }

    bool writeBytes(const std::filesystem::path &path, const std::vector<char> &bytes)
    {
        std::ofstream file(path, std::ios::binary);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return static_cast<bool>(file);
    }

    bool writeOverlayConfig(const std::filesystem::path &configPath, const std::filesystem::path &input,
                            const std::filesystem::path &output, bool singleFile, const std::string &overlayExtra)
    {
        std::ofstream config(configPath);
        config << "[general]\n";
        config << "input = \"" << input.generic_string() << "\"\n";
        config << "output = \"" << output.generic_string() << "\"\n";
        config << "single_file_output = " << (singleFile ? "true" : "false") << "\n";
        config << "output_worker_threads = 1\n";
        config << "entry_points = [\"ovl_b@0x400038\"]\n\n";
        config << "[overlay]\n";
        config << "name = \"unit_ovl\"\n";
        config << "load_address = 0x400000\n";
        config << "code_offset = 0x10\n";
        config << overlayExtra;
        return static_cast<bool>(config);
    }

    const std::string kSignature8 = "signature_size = 8\n";

    // One PT_LOAD segment at `base` (filesz = payload size, memsz = 2x), entry at `entry`.
    bool writeTestElf(const std::filesystem::path &path, uint32_t base, uint32_t entry, const std::vector<char> &payload)
    {
        ELFIO::elfio writer;
        writer.create(ELFIO::ELFCLASS32, ELFIO::ELFDATA2LSB);
        writer.set_type(ELFIO::ET_EXEC);
        writer.set_machine(ELFIO::EM_MIPS);
        writer.set_entry(entry);
        ELFIO::section *text = writer.sections.add(".text");
        text->set_type(ELFIO::SHT_PROGBITS);
        text->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_EXECINSTR);
        text->set_addr_align(4);
        text->set_address(base);
        text->set_data(payload.data(), static_cast<ELFIO::Elf_Word>(payload.size()));
        ELFIO::segment *seg = writer.segments.add();
        seg->set_type(ELFIO::PT_LOAD);
        seg->set_flags(ELFIO::PF_R | ELFIO::PF_X);
        seg->set_virtual_address(base);
        seg->set_physical_address(base);
        seg->set_file_size(payload.size());
        seg->set_memory_size(payload.size() * 2u);
        seg->add_section_index(text->get_index(), text->get_addr_align());
        return writer.save(path.string());
    }

    // Sets an environment variable for one test and restores the previous value.
    struct ScopedEnv
    {
        const char *name;
        std::optional<std::string> before;
        ScopedEnv(const char *key, const char *value) : name(key)
        {
            if (const char *old = std::getenv(key))
                before = old;
            set(value);
        }
        void set(const char *value)
        {
#ifdef _WIN32
            _putenv_s(name, value ? value : "");
#else
            if (value)
                setenv(name, value, 1);
            else
                unsetenv(name);
#endif
        }
        ~ScopedEnv() { set(before ? before->c_str() : nullptr); }
    };

    uint32_t fileCrc32(const std::filesystem::path &path)
    {
        const std::string bytes = readText(path);
        uint32_t crc = 0xFFFFFFFFu;
        for (unsigned char byte : bytes)
        {
            crc ^= byte;
            for (int bit = 0; bit < 8; ++bit)
                crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1u)) : (crc >> 1u);
        }
        return ~crc;
    }

    bool recompileOverlay(const std::filesystem::path &configPath)
    {
        PS2Recompiler recompiler(configPath.string());
        if (!recompiler.initialize() || !recompiler.recompile())
            return false;
        recompiler.generateOutput();
        return true;
    }
}

void register_ps2_overlay_tests()
{
    MiniTest::Case("PS2Overlays", [](TestCase &tc)
    {
        tc.Run("nothing registered: no address is covered", [](TestCase &t)
        {
            ps2_overlays::clear();
            std::vector<uint8_t> ram(PS2_RAM_SIZE, 0u);
            t.Equals(ps2_overlays::registeredCount(), static_cast<size_t>(0), "registry starts empty");
            t.IsFalse(ps2_overlays::mayCover(0u), "address 0 must not be covered");
            t.IsFalse(ps2_overlays::mayCover(kBase + 0x10u), "no range is covered");
            t.IsFalse(ps2_overlays::mayCover(0xFFFFFFFCu), "the top address must not be covered");
            t.IsTrue(ps2_overlays::resolve(ram.data(), kBase + 0x10u).resolution == ps2_overlays::Resolution::NotCovered,
                     "resolve reports NotCovered");
            t.IsTrue(ps2_overlays::describeResident(ram.data()).empty(), "no areas to describe");
        });

        tc.Run("dispatch follows the signature resident in RAM", [](TestCase &t)
        {
            ps2_overlays::clear();
            std::vector<uint8_t> ram(PS2_RAM_SIZE, 0u);
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_a", kBase, 0x100u, kSigA, 4u, kEntriesA, 2u)) ==
                         ps2_overlays::Status::Ok, "image A registers");
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_b", kBase, 0x80u, kSigB, 4u, kEntriesB, 1u)) ==
                         ps2_overlays::Status::Ok, "image B shares the load address");
            t.Equals(ps2_overlays::registeredCount(), static_cast<size_t>(2), "two images registered");
            t.IsTrue(ps2_overlays::mayCover(kBase) && ps2_overlays::mayCover(kBase + 0xFCu), "image range covered");
            t.IsFalse(ps2_overlays::mayCover(kBase - 4u) || ps2_overlays::mayCover(kBase + 0x100u),
                      "outside the images is not covered");

            t.IsTrue(ps2_overlays::resolve(ram.data(), kBase + 0x10u).resolution == ps2_overlays::Resolution::NotCovered,
                     "neither signature in RAM: not covered");
            place(ram, kBase, kSigA, 4u);
            ps2_overlays::Lookup a = ps2_overlays::resolve(ram.data(), kBase + 0x10u);
            t.IsTrue(a.resolution == ps2_overlays::Resolution::Found && a.function == &overlayFnA, "A resident: A's function");
            t.IsTrue(a.image != nullptr && std::string(a.image) == "ovl_a", "A is named");
            t.IsTrue(std::string(ps2_overlays::residentImage(ram.data(), kBase)) == "ovl_a", "residentImage reports A");

            place(ram, kBase, kSigB, 4u);
            ps2_overlays::Lookup b = ps2_overlays::resolve(ram.data(), kBase + 0x10u);
            t.IsTrue(b.resolution == ps2_overlays::Resolution::Found && b.function == &overlayFnB, "B resident: B's function");
            t.IsTrue(ps2_overlays::resolve(ram.data(), kBase + 0x40u).resolution == ps2_overlays::Resolution::Missing,
                     "B covers 0x40 but has no function there: A's entry must not leak through");
            place(ram, kBase, kSigA, 4u);
            t.IsTrue(ps2_overlays::resolve(ram.data(), kBase + 0x40u).function == &overlayFnA, "switching back to A");
            t.IsTrue(ps2_overlays::resolve(ram.data(), kBase + 0x12u).resolution == ps2_overlays::Resolution::NotCovered,
                     "unaligned addresses are left to the main table");
            ps2_overlays::clear();
        });

        tc.Run("a resident image owns its whole range", [](TestCase &t)
        {
            ps2_overlays::clear();
            std::vector<uint8_t> ram(PS2_RAM_SIZE, 0u);
            const ps2_overlays::Entry entries[] = {{kBase + 0x10u, &overlayFnB}};
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_b", kBase, 0x80u, kSigB, 4u, entries, 1u)) ==
                         ps2_overlays::Status::Ok, "image registers");
            place(ram, kBase, kSigB, 4u);
            const ps2_overlays::Lookup inside = ps2_overlays::resolve(ram.data(), kBase + 0x40u);
            t.IsTrue(inside.resolution == ps2_overlays::Resolution::Missing && inside.function == nullptr,
                     "an address inside the image without an entry is Missing");
            t.IsTrue(ps2_overlays::resolve(ram.data(), kBase + 0x80u).resolution == ps2_overlays::Resolution::NotCovered,
                     "the first byte after the image is not covered");
            ps2_overlays::clear();
        });

        tc.Run("a smaller image inside a larger one wins its own range", [](TestCase &t)
        {
            ps2_overlays::clear();
            std::vector<uint8_t> ram(PS2_RAM_SIZE, 0u);
            const uint32_t inner = kBase + 0x10000u;
            const ps2_overlays::Entry outerEntries[] = {{kBase + 0x100u, &overlayFnA}, {inner + 0x100u, &overlayFnA},
                                                        {inner + 0x2000u, &overlayFnA}};
            const ps2_overlays::Entry innerEntries[] = {{inner + 0x100u, &overlayFnB}};
            t.IsTrue(ps2_overlays::registerImage(makeImage("outer", kBase, 0x20000u, kSigA, 4u, outerEntries, 3u)) ==
                         ps2_overlays::Status::Ok, "outer image registers");
            t.IsTrue(ps2_overlays::registerImage(makeImage("inner", inner, 0x1000u, kSigB, 4u, innerEntries, 1u)) ==
                         ps2_overlays::Status::Ok, "inner image at a different load address registers");
            place(ram, kBase, kSigA, 4u);
            t.IsTrue(ps2_overlays::resolve(ram.data(), inner + 0x100u).function == &overlayFnA,
                     "inner not resident: the outer image's code runs");
            place(ram, inner, kSigB, 4u);
            t.IsTrue(ps2_overlays::resolve(ram.data(), inner + 0x100u).function == &overlayFnB,
                     "inner resident: the higher load address wins");
            t.IsTrue(ps2_overlays::resolve(ram.data(), kBase + 0x100u).function == &overlayFnA,
                     "below the inner image the outer image still dispatches");
            t.IsTrue(ps2_overlays::resolve(ram.data(), inner + 0x2000u).function == &overlayFnA,
                     "beyond the inner image's size the outer image dispatches");
            const std::string described = ps2_overlays::describeResident(ram.data());
            t.IsTrue(described == "0x00410000=inner 0x00400000=outer", "describeResident lists areas: " + described);
            ps2_overlays::clear();
        });

        tc.Run("invalid descriptions are rejected", [](TestCase &t)
        {
            ps2_overlays::clear();
            using ps2_overlays::Status;
            const uint8_t big[257] = {};
            const ps2_overlays::Entry unsorted[] = {{kBase + 0x20u, &overlayFnA}, {kBase + 0x10u, &overlayFnA}};
            const ps2_overlays::Entry duplicate[] = {{kBase + 0x10u, &overlayFnA}, {kBase + 0x10u, &overlayFnA}};
            const ps2_overlays::Entry unaligned[] = {{kBase + 0x12u, &overlayFnA}};
            const ps2_overlays::Entry outside[] = {{kBase + 0x100u, &overlayFnA}};
            const ps2_overlays::Entry below[] = {{kBase - 4u, &overlayFnA}};
            const ps2_overlays::Entry nullFn[] = {{kBase + 0x10u, nullptr}};
            t.IsTrue(ps2_overlays::registerImage(makeImage(nullptr, kBase, 0x100u, kSigA, 4u, kEntriesA, 2u)) == Status::InvalidImage, "null name");
            t.IsTrue(ps2_overlays::registerImage(makeImage("", kBase, 0x100u, kSigA, 4u, kEntriesA, 2u)) == Status::InvalidImage, "empty name");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 0u, kEntriesA, 2u)) == Status::InvalidImage, "empty signature");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x200u, big, 257u, kEntriesA, 2u)) == Status::InvalidImage, "signature over 256 bytes");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, nullptr, 4u, kEntriesA, 2u)) == Status::InvalidImage, "null signature");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, kEntriesA, 2u, 0xFDu)) == Status::InvalidImage, "signature past the image end");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0u, kSigA, 4u, kEntriesA, 2u)) == Status::InvalidImage, "empty image");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", PS2_RAM_SIZE - 0x80u, 0x100u, kSigA, 4u, kEntriesA, 2u)) == Status::InvalidImage, "image beyond EE RAM");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, nullptr, 2u)) == Status::InvalidImage, "null entries");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, kEntriesA, 0u)) == Status::InvalidImage, "no entries");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, unsorted, 2u)) == Status::BadEntries, "unsorted entries");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, duplicate, 2u)) == Status::BadEntries, "duplicate entries");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, unaligned, 1u)) == Status::BadEntries, "unaligned entry");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, outside, 1u)) == Status::BadEntries, "entry past the image");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, below, 1u)) == Status::BadEntries, "entry below the image");
            t.IsTrue(ps2_overlays::registerImage(makeImage("x", kBase, 0x100u, kSigA, 4u, nullFn, 1u)) == Status::BadEntries, "null function");
            t.Equals(ps2_overlays::registeredCount(), static_cast<size_t>(0), "nothing registered after rejections");
            t.IsFalse(ps2_overlays::mayCover(kBase), "rejections publish no range");
            ps2_overlays::clear();
        });

        tc.Run("ambiguous signatures and duplicate names are rejected", [](TestCase &t)
        {
            ps2_overlays::clear();
            using ps2_overlays::Status;
            const uint8_t sigAB[] = {'O', 'V', 'L', 'A', 'B'};
            const uint8_t sigTail[] = {'Z', 'Z'};
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_a", kBase, 0x100u, kSigA, 4u, kEntriesA, 2u)) == Status::Ok, "A registers");
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_a", kBase + 0x1000u, 0x100u, kSigB, 4u, kEntriesB, 0u)) == Status::InvalidImage,
                     "validation runs before the duplicate-name check");
            const ps2_overlays::Entry other[] = {{kBase + 0x1010u, &overlayFnB}};
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_a", kBase + 0x1000u, 0x100u, kSigB, 4u, other, 1u)) == Status::DuplicateName,
                     "names are unique across load addresses");
            t.IsTrue(ps2_overlays::registerImage(makeImage("same", kBase, 0x100u, kSigA, 4u, kEntriesB, 1u)) == Status::AmbiguousSignature,
                     "an identical signature at the same load address");
            t.IsTrue(ps2_overlays::registerImage(makeImage("longer", kBase, 0x100u, sigAB, 5u, kEntriesB, 1u)) == Status::AmbiguousSignature,
                     "a signature that extends another one matches the same RAM");
            t.IsTrue(ps2_overlays::registerImage(makeImage("apart", kBase, 0x100u, sigTail, 2u, kEntriesB, 1u, 0x20u)) == Status::AmbiguousSignature,
                     "non-overlapping signature ranges can both match");
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_b", kBase, 0x80u, kSigB, 4u, kEntriesB, 1u)) == Status::Ok,
                     "a signature differing in an overlapping byte registers");
            t.Equals(ps2_overlays::registeredCount(), static_cast<size_t>(2), "only the valid images remain");
            ps2_overlays::clear();
        });

        tc.Run("registration copies the description", [](TestCase &t)
        {
            ps2_overlays::clear();
            std::vector<uint8_t> ram(PS2_RAM_SIZE, 0u);
            {
                std::string name = "transient";
                uint8_t signature[] = {1u, 2u, 3u, 4u};
                ps2_overlays::Entry entries[] = {{kBase + 0x10u, &overlayFnC}};
                t.IsTrue(ps2_overlays::registerImage(makeImage(name.c_str(), kBase, 0x40u, signature, 4u, entries, 1u)) ==
                             ps2_overlays::Status::Ok, "image registers from temporary storage");
                name.assign("overwritten");
                std::memset(signature, 0xEE, sizeof(signature));
                entries[0].function = &overlayFnA;
            }
            const uint8_t resident[] = {1u, 2u, 3u, 4u};
            place(ram, kBase, resident, 4u);
            const ps2_overlays::Lookup lookup = ps2_overlays::resolve(ram.data(), kBase + 0x10u);
            t.IsTrue(lookup.function == &overlayFnC, "the copied entry table is used");
            t.IsTrue(lookup.image != nullptr && std::string(lookup.image) == "transient", "the copied name is used");
            ps2_overlays::clear();
        });

        tc.Run("clear empties the registry", [](TestCase &t)
        {
            ps2_overlays::clear();
            std::vector<uint8_t> ram(PS2_RAM_SIZE, 0u);
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_a", kBase, 0x100u, kSigA, 4u, kEntriesA, 2u)) ==
                         ps2_overlays::Status::Ok, "image registers");
            place(ram, kBase, kSigA, 4u);
            ps2_overlays::clear();
            t.Equals(ps2_overlays::registeredCount(), static_cast<size_t>(0), "registry empty after clear");
            t.IsFalse(ps2_overlays::mayCover(kBase + 0x10u), "range disabled after clear");
            t.IsTrue(ps2_overlays::resolve(ram.data(), kBase + 0x10u).resolution == ps2_overlays::Resolution::NotCovered,
                     "the resident signature no longer dispatches");
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_a", kBase, 0x100u, kSigA, 4u, kEntriesA, 2u)) ==
                         ps2_overlays::Status::Ok, "the same name registers again after clear");
            ps2_overlays::clear();
        });

        tc.Run("the catalog stays passive until installed", [](TestCase &t)
        {
            ps2_overlays::clear();
            std::vector<uint8_t> ram(PS2_RAM_SIZE, 0u);
            place(ram, 0x00500000u, kCatalogSig, 4u);
            t.IsTrue(ps2_overlays::catalogSize() >= 1u, "the test image is in the catalog");
            t.Equals(ps2_overlays::registeredCount(), static_cast<size_t>(0), "a catalog entry is not registered by itself");
            t.IsFalse(ps2_overlays::mayCover(0x00500020u), "a catalog entry covers nothing before installation");
            const ps2_overlays::InstallReport report = ps2_overlays::installCatalog();
            t.Equals(report.installed, ps2_overlays::catalogSize(), "every catalog image installs");
            t.Equals(report.failed, static_cast<size_t>(0), "no catalog image fails");
            t.IsTrue(ps2_overlays::resolve(ram.data(), 0x00500020u).function == &overlayFnC, "installed image dispatches");
            const ps2_overlays::InstallReport again = ps2_overlays::installCatalog();
            t.Equals(again.installed, static_cast<size_t>(0), "a second installation registers nothing");
            t.Equals(again.failed, ps2_overlays::catalogSize(), "a second installation reports the duplicates");
            ps2_overlays::clear();
        });
    });

    MiniTest::Case("PS2RuntimeOverlays", [](TestCase &tc)
    {
        tc.Run("lookupFunction and hasFunction dispatch through the resident image", [](TestCase &t)
        {
            ps2_overlays::clear();
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();
            const uint32_t covered = kBase + 0x10u;
            const uint32_t uncovered = kBase + 0x20u;
            t.IsTrue(runtime.registerFunction(covered, &mainFn) && runtime.registerFunction(uncovered, &mainFn),
                     "main-table functions at the overlay's addresses");
            t.IsTrue(runtime.lookupFunction(covered) == &mainFn, "without overlays the main table is used");

            const ps2_overlays::Entry entries[] = {{covered, &overlayFnA}};
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_a", kBase, 0x100u, kSigA, 4u, entries, 1u)) ==
                         ps2_overlays::Status::Ok, "image registers");
            t.IsTrue(runtime.lookupFunction(covered) == &mainFn, "signature absent: the main table still dispatches");
            t.IsTrue(runtime.hasFunction(uncovered), "signature absent: main-table function exists");

            std::memcpy(rdram + kBase, kSigA, sizeof(kSigA));
            t.IsTrue(runtime.lookupFunction(covered) == &overlayFnA, "signature resident: the overlay dispatches");
            t.IsTrue(runtime.hasFunction(covered), "hasFunction sees the overlay entry");
            t.IsFalse(runtime.hasFunction(uncovered), "the resident image has no function where the main ELF had one");
            PS2Runtime::RecompiledFunction trap = runtime.lookupFunction(uncovered);
            t.IsTrue(trap != nullptr && trap != &mainFn, "lookup returns the missing-function trap, not stale main code");

            std::memcpy(rdram + kBase, kSigB, sizeof(kSigB));
            t.IsTrue(runtime.lookupFunction(covered) == &mainFn, "another signature: back to the main table");
            ps2_overlays::clear();
        });

        tc.Run("loadELF clears registered overlays", [](TestCase &t)
        {
            ps2_overlays::clear();
            const PS2Runtime::IoPaths savedPaths = PS2Runtime::getIoPaths();
            PS2Runtime runtime;
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_a", kBase, 0x100u, kSigA, 4u, kEntriesA, 2u)) ==
                         ps2_overlays::Status::Ok, "image registers");
            const std::filesystem::path missing = uniqueTempDir("ps2x-overlay-loadelf") / "missing.elf";
            t.IsFalse(runtime.loadELF(missing.string()), "a missing ELF fails to load");
            t.Equals(ps2_overlays::registeredCount(), static_cast<size_t>(0), "loadELF clears the registry first");
            t.IsFalse(ps2_overlays::mayCover(kBase + 0x10u), "no range remains covered");
            PS2Runtime::setIoPaths(savedPaths);
            std::error_code ignored;
            std::filesystem::remove_all(missing.parent_path(), ignored);
        });

        tc.Run("setMissesFile deduplicates missing targets, tracks hit counts, and tags resident overlays", [](TestCase &t)
        {
            ps2_overlays::clear();
            const std::filesystem::path dir = uniqueTempDir("ps2x-misses-file");
            const std::filesystem::path missesPath = dir / "misses.txt";

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();
            std::memcpy(rdram + kBase, kSigA, sizeof(kSigA));
            t.IsTrue(ps2_overlays::registerImage(makeImage("ovl_miss", kBase, 0x100u, kSigA, 4u, kEntriesA, 2u)) ==
                         ps2_overlays::Status::Ok, "overlay registers for miss attribution");

            runtime.setMissingFunctionPolicy(PS2Runtime::MissingFunctionPolicy::ContinueToTarget);
            runtime.setMissesFile(missesPath);
            t.Equals(runtime.missesFile().string(), missesPath.string(), "missesFile getter reflects configured path");

            R5900Context ctx{};
            ctx.pc = 0x00110000u;
            ctx.r[31] = _mm_set_epi64x(0, 0x00110008ll);
            runtime.reportMissingFunction(rdram, &ctx, 0x00123456u, 0x00110000u,
                                          PS2Runtime::GuestBranchKind::IndirectCall, "test");
            runtime.reportMissingFunction(rdram, &ctx, 0x00123456u, 0x00110000u,
                                          PS2Runtime::GuestBranchKind::IndirectCall, "test");

            ctx.pc = 0x00110010u;
            ctx.r[31] = _mm_set_epi64x(0, 0x00110018ll);
            runtime.reportMissingFunction(rdram, &ctx, kBase + 0x30u, 0x00110010u,
                                          PS2Runtime::GuestBranchKind::DirectCall, "test-ovl");

            runtime.flushMissesFile();
            const std::string text = readText(missesPath);
            t.IsTrue(text.find("# target_pc caller_ra source_pc module hits\n") == 0u, "header is written");
            t.IsTrue(text.find("0x00123456 caller=0x00110008 source=0x00110000 module=- hits=2\n") != std::string::npos,
                     "repeated miss is deduplicated with updated hit count");
            t.IsTrue(text.find("0x00400030 caller=0x00110018 source=0x00110010 module=ovl_miss hits=1\n") !=
                         std::string::npos,
                     "overlay miss is attributed to the resident overlay name");

            // Disabling misses file must not create a new file.
            const std::filesystem::path disabledPath = dir / "should_not_exist.txt";
            runtime.setMissesFile({});
            runtime.reportMissingFunction(rdram, &ctx, 0x00129998u, 0x00110020u,
                                          PS2Runtime::GuestBranchKind::DirectJump, "disabled");
            runtime.flushMissesFile();
            t.IsFalse(std::filesystem::exists(disabledPath), "no file written when misses logging is disabled");

            ps2_overlays::clear();
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });

        tc.Run("LoadExecPS2 loads validated ELF, clears user RAM, passes argc/argv, and rejects rom0/missing", [](TestCase &t)
        {
            ps2_overlays::clear();
            const PS2Runtime::IoPaths savedPaths = PS2Runtime::getIoPaths();
            const std::filesystem::path dir = uniqueTempDir("ps2x-loadexecps2");
            const std::filesystem::path childElf = dir / "child.elf";

            // Build a valid 32-bit little-endian MIPS PS2 ELF with one PT_LOAD (filesz=0x20, memsz=0x40).
            constexpr uint32_t kChildBase = 0x00300000u;
            constexpr uint32_t kChildEntry = 0x00300010u;
            {
                ELFIO::elfio writer;
                writer.create(ELFIO::ELFCLASS32, ELFIO::ELFDATA2LSB);
                writer.set_type(ELFIO::ET_EXEC);
                writer.set_machine(ELFIO::EM_MIPS);
                writer.set_entry(kChildEntry);

                ELFIO::section *text = writer.sections.add(".text");
                text->set_type(ELFIO::SHT_PROGBITS);
                text->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_EXECINSTR);
                text->set_addr_align(4);
                text->set_address(kChildBase);
                char payload[0x20] = {};
                std::memcpy(payload, "EXECELF1", 8u);
                const uint32_t nopWord = 0x00000000u;
                std::memcpy(payload + 0x10, &nopWord, 4u);
                text->set_data(payload, sizeof(payload));

                ELFIO::segment *seg = writer.segments.add();
                seg->set_type(ELFIO::PT_LOAD);
                seg->set_flags(ELFIO::PF_R | ELFIO::PF_X);
                seg->set_virtual_address(kChildBase);
                seg->set_physical_address(kChildBase);
                seg->set_file_size(0x20u);
                seg->set_memory_size(0x40u);
                seg->add_section_index(text->get_index(), text->get_addr_align());
                t.IsTrue(writer.save(childElf.string()), "child ELF written");
            }

            PS2Runtime::IoPaths ioPaths = savedPaths;
            ioPaths.cdRoot = dir;
            PS2Runtime::setIoPaths(ioPaths);

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();

            // Write sentinels in kernel RAM, old user RAM, and child .bss range.
            rdram[0x00004100u] = 0x5Au;
            rdram[0x00200000u] = 0xA5u;
            rdram[kChildBase + 0x28u] = 0xEEu;

            // Reject rom0: and missing targets without clobbering EE RAM.
            auto callLoadExecDirect = [&](const char *path) -> int32_t
            {
                constexpr uint32_t kPathAddr = 0x00190000u;
                std::strcpy(reinterpret_cast<char *>(rdram + kPathAddr), path);
                R5900Context ctx{};
                ctx.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(kPathAddr));
                ctx.r[5] = _mm_set_epi64x(0, 0);
                ctx.r[6] = _mm_set_epi64x(0, 0);
                ps2_syscalls::dispatchNumericSyscall(0x06u, rdram, &ctx, &runtime);
                return static_cast<int32_t>(_mm_extract_epi32(ctx.r[2], 0));
            };
            t.Equals(callLoadExecDirect("rom0:OSDSYS"), -1, "rom0: target is rejected");
            t.Equals(static_cast<uint32_t>(rdram[0x00200000u]), 0xA5u, "rejected rom0: preserves user RAM");
            t.Equals(callLoadExecDirect("cdrom0:\\missing.elf;1"), -1, "missing ELF target is rejected");
            t.Equals(static_cast<uint32_t>(rdram[0x00200000u]), 0xA5u, "rejected missing ELF preserves user RAM");

            // Now test full transition inside EeScheduler::run() dispatching into child overlay.
            struct ChildObserved
            {
                bool ran = false;
                uint32_t argc = 0u;
                std::vector<std::string> argv;
                uint8_t kernelSentinel = 0u;
                uint8_t oldUserByte = 0xFFu;
                uint8_t bssByte = 0xFFu;
            };
            static ChildObserved g_childObs{};
            g_childObs = {};

            auto childEntryFn = [](uint8_t *mem, R5900Context *ctx, PS2Runtime *rt)
            {
                g_childObs.ran = true;
                g_childObs.argc = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
                const uint32_t argvPtr = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
                for (uint32_t i = 0u; i < g_childObs.argc && i < 8u; ++i)
                {
                    uint32_t strPtr = 0u;
                    std::memcpy(&strPtr, mem + argvPtr + i * 4u, 4u);
                    if (strPtr != 0u && strPtr < PS2_RAM_SIZE)
                        g_childObs.argv.emplace_back(reinterpret_cast<const char *>(mem + strPtr));
                }
                g_childObs.kernelSentinel = mem[0x00004100u];
                g_childObs.oldUserByte = mem[0x00200000u];
                g_childObs.bssByte = mem[kChildBase + 0x28u];
                ctx->pc = 0u;
                rt->eeScheduler().requestStop();
            };

            static const uint8_t kChildSig[8] = {'E', 'X', 'E', 'C', 'E', 'L', 'F', '1'};
            static const ps2_overlays::Entry kChildEntries[] = {{kChildEntry, +childEntryFn}};
            t.IsTrue(ps2_overlays::registerImage(
                         makeImage("child_elf_ovl", kChildBase, 0x40u, kChildSig, 8u, kChildEntries, 1u)) ==
                         ps2_overlays::Status::Ok,
                     "child ELF overlay registers");

            constexpr uint32_t kBootEntry = 0x00100000u;
            auto bootFn = [](uint8_t *mem, R5900Context *ctx, PS2Runtime *rt)
            {
                constexpr uint32_t kScratch = 0x00180000u;
                const char *path = "cdrom0:\\child.elf;1";
                const char *arg0 = "--stage";
                const char *arg1 = "demo";
                const uint32_t pathAddr = kScratch;
                const uint32_t arg0Addr = kScratch + 0x40u;
                const uint32_t arg1Addr = kScratch + 0x80u;
                const uint32_t argvAddr = kScratch + 0xC0u;
                std::strcpy(reinterpret_cast<char *>(mem + pathAddr), path);
                std::strcpy(reinterpret_cast<char *>(mem + arg0Addr), arg0);
                std::strcpy(reinterpret_cast<char *>(mem + arg1Addr), arg1);
                const uint32_t ptrs[3] = {arg0Addr, arg1Addr, 0u};
                std::memcpy(mem + argvAddr, ptrs, sizeof(ptrs));

                ctx->r[4] = _mm_set_epi64x(0, static_cast<int64_t>(pathAddr));
                ctx->r[5] = _mm_set_epi64x(0, 2);
                ctx->r[6] = _mm_set_epi64x(0, static_cast<int64_t>(argvAddr));
                ps2_syscalls::dispatchNumericSyscall(0x06u, mem, ctx, rt);
                // Should not return when LoadExecPS2 succeeds.
                ctx->pc = 0u;
                rt->eeScheduler().requestStop();
            };

            t.IsTrue(runtime.registerFunction(kBootEntry, +bootFn), "boot function registers");
            R5900Context initCtx{};
            initCtx.pc = kBootEntry;
            initCtx.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x100u));
            runtime.eeScheduler().reset(rdram, initCtx);
            runtime.eeScheduler().run();

            t.IsTrue(g_childObs.ran, "child ELF entry executed after LoadExecPS2");
            t.Equals(g_childObs.argc, 3u, "LoadExecPS2 prepends filename as argv[0]");
            t.Equals(g_childObs.argv.size(), static_cast<size_t>(3u), "3 argv strings readable");
            if (g_childObs.argv.size() == 3u)
            {
                t.Equals(g_childObs.argv[0], std::string("cdrom0:\\child.elf;1"), "argv[0] is ELF filename");
                t.Equals(g_childObs.argv[1], std::string("--stage"), "argv[1] matches");
                t.Equals(g_childObs.argv[2], std::string("demo"), "argv[2] matches");
            }
            t.Equals(static_cast<uint32_t>(g_childObs.kernelSentinel), 0x5Au, "kernel space < 0x80000 preserved");
            t.Equals(static_cast<uint32_t>(g_childObs.oldUserByte), 0u, "old user RAM cleared");
            t.Equals(static_cast<uint32_t>(g_childObs.bssByte), 0u, "child ELF .bss zero-initialized");

            ps2_overlays::clear();
            PS2Runtime::setIoPaths(savedPaths);
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });

        tc.Run("ExecPS2 resets threads and transfers control with gp and argc/argv", [](TestCase &t)
        {
            ps2_overlays::clear();
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();

            constexpr uint32_t kCallerEntry = 0x00100100u;
            constexpr uint32_t kTargetEntry = 0x00100200u;
            constexpr uint32_t kTargetGp = 0x00123450u;

            struct ExecObs
            {
                bool ran = false;
                uint32_t gp = 0u;
                uint32_t argc = 0u;
                std::string arg0;
                size_t threadCount = 0u;
                uint64_t cycleAfter = 0u;
            };
            static ExecObs g_execObs{};
            static uint64_t g_cycleBefore = 0u;
            g_execObs = {};
            g_cycleBefore = 0u;

            auto callerFn = [](uint8_t *mem, R5900Context *ctx, PS2Runtime *rt)
            {
                // Spawn a dormant extra thread to confirm resetForExec cleans up old threads.
                EeThreadCreateParams spec{};
                spec.entry = kCallerEntry;
                spec.stack = 0x00170000u;
                spec.stackSize = 0x1000u;
                spec.gp = 0u;
                spec.priority = 32;
                (void)rt->eeScheduler().createThread(spec);
                rt->eeScheduler().accountCycles(1000u);
                rt->eeScheduler().publishSnapshot();
                g_cycleBefore = rt->eeScheduler().snapshot().eeCycle;

                constexpr uint32_t kArgStr = 0x00181000u;
                constexpr uint32_t kArgv = 0x00181040u;
                std::strcpy(reinterpret_cast<char *>(mem + kArgStr), "direct-arg");
                const uint32_t ptrs[2] = {kArgStr, 0u};
                std::memcpy(mem + kArgv, ptrs, sizeof(ptrs));

                ctx->r[4] = _mm_set_epi64x(0, static_cast<int64_t>(kTargetEntry));
                ctx->r[5] = _mm_set_epi64x(0, static_cast<int64_t>(kTargetGp));
                ctx->r[6] = _mm_set_epi64x(0, 1);
                ctx->r[7] = _mm_set_epi64x(0, static_cast<int64_t>(kArgv));
                ps2_syscalls::dispatchNumericSyscall(0x07u, mem, ctx, rt);
                ctx->pc = 0u;
                rt->eeScheduler().requestStop();
            };

            auto targetFn = [](uint8_t *mem, R5900Context *ctx, PS2Runtime *rt)
            {
                g_execObs.ran = true;
                g_execObs.gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
                g_execObs.argc = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
                const uint32_t argvPtr = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
                uint32_t strPtr = 0u;
                std::memcpy(&strPtr, mem + argvPtr, 4u);
                if (strPtr != 0u && strPtr < PS2_RAM_SIZE)
                    g_execObs.arg0 = reinterpret_cast<const char *>(mem + strPtr);
                rt->eeScheduler().publishSnapshot();
                const EeKernelSnapshot snap = rt->eeScheduler().snapshot();
                g_execObs.threadCount = snap.threads.size();
                g_execObs.cycleAfter = snap.eeCycle;
                ctx->pc = 0u;
                rt->eeScheduler().requestStop();
            };

            t.IsTrue(runtime.registerFunction(kCallerEntry, +callerFn), "caller registers");
            t.IsTrue(runtime.registerFunction(kTargetEntry, +targetFn), "target registers");
            R5900Context initCtx{};
            initCtx.pc = kCallerEntry;
            initCtx.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x100u));
            runtime.eeScheduler().reset(rdram, initCtx);
            runtime.eeScheduler().run();

            t.IsTrue(g_execObs.ran, "ExecPS2 target entry executed");
            t.Equals(g_execObs.gp, kTargetGp, "ExecPS2 sets target $gp");
            t.Equals(g_execObs.argc, 1u, "ExecPS2 passes argc");
            t.Equals(g_execObs.arg0, std::string("direct-arg"), "ExecPS2 marshals argv strings");
            t.Equals(g_execObs.threadCount, static_cast<size_t>(1u), "old threads are cleared by ExecPS2");
            t.IsTrue(g_execObs.cycleAfter >= g_cycleBefore, "monotonic EE cycle is preserved across ExecPS2");
        });

        tc.Run("exec refuses code that was not recompiled and forgets the old program's SIF state", [](TestCase &t)
        {
            ps2_overlays::clear();
            const PS2Runtime::IoPaths savedPaths = PS2Runtime::getIoPaths();
            const std::filesystem::path dir = uniqueTempDir("ps2x-exec-coverage");
            constexpr uint32_t kChildBase = 0x00340000u;
            constexpr uint32_t kChildEntry = 0x00340010u;
            constexpr uint32_t kNoCode = 0x00350000u;
            constexpr uint32_t kCmdHandler = 0x00341000u;
            constexpr uint32_t kRpcServerFn = 0x00341100u;
            std::vector<char> payload(0x20u, 0);
            std::memcpy(payload.data(), "UNTRUST1", 8u);
            t.IsTrue(writeTestElf(dir / "other.elf", kChildBase, kChildEntry, payload), "child ELF written");
            PS2Runtime::IoPaths ioPaths = savedPaths;
            ioPaths.cdRoot = dir;
            PS2Runtime::setIoPaths(ioPaths);

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();
            R5900Context initCtx{};
            initCtx.pc = 0x00100000u;
            initCtx.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x100u));
            runtime.eeScheduler().reset(rdram, initCtx);
            rdram[0x00200000u] = 0xA5u;

            auto syscall = [&](uint32_t number, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, R5900Context &ctx) {
                ctx.r[2] = _mm_setzero_si128();
                ctx.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(a0));
                ctx.r[5] = _mm_set_epi64x(0, static_cast<int64_t>(a1));
                ctx.r[6] = _mm_set_epi64x(0, static_cast<int64_t>(a2));
                ctx.r[7] = _mm_set_epi64x(0, static_cast<int64_t>(a3));
                ps2_syscalls::dispatchNumericSyscall(number, rdram, &ctx, &runtime);
                return static_cast<int32_t>(_mm_extract_epi32(ctx.r[2], 0));
            };
            constexpr uint32_t kPathAddr = 0x00190000u;
            std::strcpy(reinterpret_cast<char *>(rdram + kPathAddr), "cdrom0:\\other.elf;1");

            // An ELF that is neither the boot ELF, declared, nor covered by an overlay image is refused untouched.
            R5900Context ctx{};
            ctx.pc = 0x00100000u;
            t.Equals(syscall(0x06u, kPathAddr, 0u, 0u, 0u, ctx), -1, "unrecompiled ELF is refused");
            t.Equals(static_cast<uint32_t>(rdram[0x00200000u]), 0xA5u, "refusal leaves user RAM alone");
            t.Equals(static_cast<uint32_t>(rdram[kChildBase]), 0u, "refusal loads nothing");

            // Declaring the CRC32 is not enough while the function table has nothing at the entry.
            runtime.trustExecElfCrc32(fileCrc32(dir / "other.elf"));
            t.Equals(syscall(0x06u, kPathAddr, 0u, 0u, 0u, ctx), -1, "declared ELF without code at its entry is refused");
            t.Equals(static_cast<uint32_t>(rdram[0x00200000u]), 0xA5u, "user RAM still intact");

            // ExecPS2 into an address with no function is refused before anything is reset.
            t.Equals(syscall(0x07u, kNoCode, 0u, 0u, 0u, ctx), -1, "ExecPS2 without a function at the entry is refused");
            t.Equals(ctx.pc, 0x00100000u, "refused ExecPS2 leaves the caller's pc");

            // The old program's SIF command handler and EE RPC server, to be forgotten by the exec below.
            auto noop = [](uint8_t *, R5900Context *c, PS2Runtime *) { c->pc = 0u; };
            t.IsTrue(runtime.registerFunction(kCmdHandler, +noop), "command handler function registers");
            t.IsTrue(runtime.registerFunction(kRpcServerFn, +noop), "RPC server function registers");
            R5900Context sif{};
            sif.r[4] = _mm_set_epi64x(0, 0x12);
            sif.r[5] = _mm_set_epi64x(0, static_cast<int64_t>(kCmdHandler));
            sif.r[6] = _mm_setzero_si128();
            ps2_stubs::sceSifAddCmdHandler(rdram, &sif, &runtime);
            constexpr uint32_t kQd = 0x00028000u;
            constexpr uint32_t kSd = 0x00028100u;
            constexpr uint32_t kSid = 0x20000777u;
            constexpr uint32_t kStack = 0x00080000u;
            ps2_syscalls::SifInitRpc(rdram, &sif, &runtime);
            sif.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(kQd));
            sif.r[5] = _mm_set_epi64x(0, 1);
            ps2_syscalls::SifSetRpcQueue(rdram, &sif, &runtime);
            std::memset(rdram + kStack + 0x10u, 0, 8u);
            std::memcpy(rdram + kStack + 0x18u, &kQd, 4u);
            sif.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(kStack));
            sif.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(kSd));
            sif.r[5] = _mm_set_epi64x(0, static_cast<int64_t>(kSid));
            sif.r[6] = _mm_set_epi64x(0, static_cast<int64_t>(kRpcServerFn));
            sif.r[7] = _mm_set_epi64x(0, 0x00028300);
            ps2_syscalls::SifRegisterRpc(rdram, &sif, &runtime);
            uint32_t server = 0u, buff = 0u, cbuff = 0u;
            t.IsTrue(ps2_syscalls::findEeRpcServer(rdram, kSid, server, buff, cbuff), "EE RPC server registered");

            // With a function at the entry, the declared ELF is accepted, loaded, and the old SIF state is gone.
            auto childFn = [](uint8_t *, R5900Context *c, PS2Runtime *) { c->pc = 0u; };
            t.IsTrue(runtime.registerFunction(kChildEntry, +childFn), "child entry function registers");
            t.Equals(syscall(0x06u, kPathAddr, 0u, 0u, 0u, ctx), 0, "declared ELF with code at its entry is accepted");
            t.Equals(ctx.pc, kChildEntry, "control moves to the child entry");
            t.Equals(static_cast<uint32_t>(rdram[kChildBase]), static_cast<uint32_t>('U'), "child image loaded");
            t.Equals(static_cast<uint32_t>(rdram[0x00200000u]), 0u, "old user RAM cleared");
            const uint8_t packet[16] = {};
            t.IsFalse(ps2_stubs::dispatchSifCommand(rdram, &runtime, 0x12u, packet, sizeof(packet)),
                      "old SIF command handler is forgotten");
            t.IsFalse(ps2_syscalls::findEeRpcServer(rdram, kSid, server, buff, cbuff), "old EE RPC server is forgotten");

            runtime.registerFunction(kCmdHandler, nullptr);
            runtime.registerFunction(kRpcServerFn, nullptr);
            runtime.registerFunction(kChildEntry, nullptr);
            ps2_overlays::clear();
            PS2Runtime::setIoPaths(savedPaths);
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });

        tc.Run("PS2_EXEC_TRUSTED_CRC32 declares an exec target as trustExecElfCrc32 does", [](TestCase &t)
        {
            ps2_overlays::clear();
            const PS2Runtime::IoPaths savedPaths = PS2Runtime::getIoPaths();
            const std::filesystem::path dir = uniqueTempDir("ps2x-exec-trusted-env");
            constexpr uint32_t kChildBase = 0x00360000u;
            constexpr uint32_t kChildEntry = 0x00360010u;
            std::vector<char> payload(0x20u, 0);
            std::memcpy(payload.data(), "ENVTRUST", 8u);
            t.IsTrue(writeTestElf(dir / "other.elf", kChildBase, kChildEntry, payload), "child ELF written");
            PS2Runtime::IoPaths ioPaths = savedPaths;
            ioPaths.cdRoot = dir;
            PS2Runtime::setIoPaths(ioPaths);

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();
            R5900Context initCtx{};
            initCtx.pc = 0x00100000u;
            initCtx.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x100u));
            runtime.eeScheduler().reset(rdram, initCtx);
            auto childFn = [](uint8_t *, R5900Context *c, PS2Runtime *) { c->pc = 0u; };
            t.IsTrue(runtime.registerFunction(kChildEntry, +childFn), "child entry function registers");
            constexpr uint32_t kPathAddr = 0x00190000u;
            std::strcpy(reinterpret_cast<char *>(rdram + kPathAddr), "cdrom0:\\other.elf;1");
            auto loadExec = [&]() {
                R5900Context ctx{};
                ctx.pc = 0x00100000u;
                ctx.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(kPathAddr));
                ps2_syscalls::dispatchNumericSyscall(0x06u, rdram, &ctx, &runtime);
                return static_cast<int32_t>(_mm_extract_epi32(ctx.r[2], 0));
            };

            char crc[16];
            std::snprintf(crc, sizeof(crc), "%08X", fileCrc32(dir / "other.elf"));
            const std::string malformed = std::string("zz") + crc + ",0x" + crc + "q";
            const std::string listed = std::string("12345678, ,0x") + crc + " ,";
            ScopedEnv env("PS2_EXEC_TRUSTED_CRC32", nullptr);
            t.Equals(loadExec(), -1, "without the variable the ELF is refused");
            env.set(malformed.c_str());
            t.Equals(loadExec(), -1, "malformed entries declare nothing");
            t.Equals(static_cast<uint32_t>(rdram[kChildBase]), 0u, "a refused ELF loads nothing");
            env.set(listed.c_str());
            t.Equals(loadExec(), 0, "a listed CRC32 (0x prefix, spaces, empty items) declares the ELF");
            t.Equals(static_cast<uint32_t>(rdram[kChildBase]), static_cast<uint32_t>('E'), "child image loaded");

            runtime.registerFunction(kChildEntry, nullptr);
            ps2_overlays::clear();
            PS2Runtime::setIoPaths(savedPaths);
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });
    });

    MiniTest::Case("PS2RecompilerOverlays", [](TestCase &tc)
    {
        tc.Run("config manager parses and validates [overlay]", [](TestCase &t)
        {
            const std::filesystem::path dir = uniqueTempDir("ps2recomp-overlay-config");
            auto load = [&](const std::string &overlay) -> RecompilerConfig
            {
                const std::filesystem::path path = dir / "config.toml";
                std::ofstream file(path);
                file << "[general]\ninput = \"image.bin\"\noutput = \"out\"\n\n[overlay]\n" << overlay;
                file.close();
                return ConfigManager(path.string()).loadConfig();
            };
            auto rejects = [&](const std::string &overlay)
            {
                try
                {
                    (void)load(overlay);
                }
                catch (const std::exception &)
                {
                    return true;
                }
                return false;
            };
            const RecompilerConfig config = load("name = \"stage_1\"\nload_address = \"0x00D00000\"\nimage_size = 0x1400\n"
                                                 "signature_offset = 4\nsignature_size = 64\ninput_format = \"raw\"\n"
                                                 "code_offset = 0x40\ncode_size = 0x1000\nbss_size = 0x200\nentry = 0xD00080\n");
            t.IsTrue(config.overlay.enabled, "[overlay] enables overlay output");
            t.Equals(config.overlay.name, std::string("stage_1"), "name parses");
            t.Equals(config.overlay.loadAddress, 0x00D00000u, "load address parses from a string");
            t.Equals(config.overlay.imageSize, 0x1400u, "image size parses");
            t.Equals(config.overlay.signatureOffset, 4u, "signature offset parses");
            t.Equals(config.overlay.signatureSize, 64u, "signature size parses");
            t.IsTrue(config.overlay.inputFormat == OverlayConfig::InputFormat::Raw, "input format parses");
            t.Equals(config.overlay.rawCodeOffset, 0x40u, "code offset parses");
            t.Equals(config.overlay.rawCodeSize, 0x1000u, "code size parses");
            t.Equals(config.overlay.rawBssSize, 0x200u, "bss size parses");
            t.Equals(config.overlay.rawEntry, 0xD00080u, "entry parses");

            const std::string valid = "load_address = 0x400000\nsignature_size = 4\n";
            t.IsTrue(rejects(valid), "a name is required");
            t.IsTrue(rejects("name = \"1abc\"\n" + valid), "a name must not start with a digit");
            t.IsTrue(rejects("name = \"a-b\"\n" + valid), "a name must be an identifier");
            t.IsTrue(rejects("name = \"" + std::string(65, 'a') + "\"\n" + valid), "a name is at most 64 characters");
            t.IsTrue(rejects("name = \"a\"\nsignature_size = 4\n"), "load_address is required");
            t.IsTrue(rejects("name = \"a\"\nload_address = 0x400002\nsignature_size = 4\n"), "load_address is aligned");
            t.IsTrue(rejects("name = \"a\"\nload_address = 0x2000000\nsignature_size = 4\n"), "load_address is inside EE RAM");
            t.IsTrue(rejects("name = \"a\"\nload_address = 0x400000\n"), "signature_size is required");
            t.IsTrue(rejects("name = \"a\"\nload_address = 0x400000\nsignature_size = 0\n"), "signature_size >= 1");
            t.IsTrue(rejects("name = \"a\"\nload_address = 0x400000\nsignature_size = 257\n"), "signature_size <= 256");
            t.IsTrue(rejects("name = \"a\"\n" + valid + "input_format = \"bin\"\n"), "unknown input formats are rejected");
            t.IsTrue(rejects("name = \"a\"\n" + valid + "code_offset = 2\n"), "code_offset is aligned");
            t.IsTrue(rejects("name = \"a\"\nload_address = \"0x40zz\"\nsignature_size = 4\n"), "malformed numbers are rejected");
            t.IsTrue(rejects("name = \"a\"\nload_address = -4\nsignature_size = 4\n"), "negative numbers are rejected");
            t.IsTrue(rejects("name = \"a\"\n" + valid + "imag_size = 0x100\n"), "misspelled keys are rejected");
            t.IsFalse(rejects("name = \"a\"\n" + valid), "the minimal overlay configuration loads");

            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });

        tc.Run("raw image recompiles into namespaced overlay output", [](TestCase &t)
        {
            const std::filesystem::path dir = uniqueTempDir("ps2recomp-overlay-raw");
            const std::filesystem::path image = dir / "unit.bin";
            const std::filesystem::path out = dir / "out";
            const std::filesystem::path config = dir / "overlay.toml";
            t.IsTrue(writeBytes(image, makeRawOverlayImage()) && writeOverlayConfig(config, image, out, true, kSignature8),
                     "inputs are written");
            t.IsTrue(recompileOverlay(config), "the raw image recompiles");

            t.IsFalse(std::filesystem::exists(out / "register_functions.cpp"), "no dense table for an overlay");
            t.IsFalse(std::filesystem::exists(out / "ps2_recompiled_functions.h"), "no main-ELF header names");
            const std::string header = readText(out / "unit_ovl_functions.h");
            const std::string stubs = readText(out / "unit_ovl_stubs.h");
            const std::string code = readText(out / "unit_ovl_functions.cpp");
            const std::string registration = readText(out / "unit_ovl_overlay.cpp");
            const std::string registrationHeader = readText(out / "unit_ovl_overlay.h");
            t.IsTrue(header.find("namespace ps2x_overlay_unit_ovl {") != std::string::npos, "declarations in the overlay namespace");
            t.IsTrue(header.find("PS2X_OVERLAY_unit_ovl_FUNCTIONS_H") != std::string::npos, "overlay-specific include guard");
            t.IsTrue(stubs.find("namespace ps2x_overlay_unit_ovl {") != std::string::npos, "stub declarations in the namespace");
            t.IsTrue(code.find("#include \"unit_ovl_functions.h\"") != std::string::npos, "sources include their own header by path");
            t.IsTrue(code.find("namespace ps2x_overlay_unit_ovl {") != std::string::npos &&
                         code.find("} // namespace ps2x_overlay_unit_ovl") != std::string::npos, "code in the overlay namespace");
            t.IsTrue(code.find("0x400010") != std::string::npos && code.find("0x400038") != std::string::npos,
                     "both functions are generated");
            t.IsTrue(code.find("dispatchGuestBranch(rdram, ctx, 0x100000u") != std::string::npos,
                     "calls into the main ELF go through runtime dispatch");
            t.IsTrue(registration.find("{0x400010u, &") != std::string::npos &&
                         registration.find("{0x400038u, &") != std::string::npos, "entries register both functions");
            t.IsTrue(registration.find("0x54, 0x45, 0x53, 0x54, 0x4f, 0x56, 0x4c, 0x31,") != std::string::npos,
                     "the signature bytes come from the image");
            t.IsTrue(registration.find("0x400000u, // load address") != std::string::npos, "load address recorded");
            t.IsTrue(registration.find("0x40u, // image size") != std::string::npos, "image size defaults to the file size");
            t.IsTrue(registration.find("0x0u, // signature offset") != std::string::npos, "signature offset recorded");
            t.IsTrue(registration.find("bool ps2x_register_overlay_unit_ovl()") != std::string::npos, "explicit registration function");
            t.IsTrue(registration.find("ps2_overlays::CatalogRegistrar") != std::string::npos, "passive catalog entry");
            t.IsTrue(registration.find("g_ps2RecompiledFunctionTable") == std::string::npos, "the dense table is untouched");
            t.IsTrue(registrationHeader.find("bool ps2x_register_overlay_unit_ovl();") != std::string::npos,
                     "the registration header declares the function");

            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });

        tc.Run("per-function overlay files carry the overlay prefix", [](TestCase &t)
        {
            const std::filesystem::path dir = uniqueTempDir("ps2recomp-overlay-files");
            const std::filesystem::path image = dir / "unit.bin";
            const std::filesystem::path out = dir / "out";
            const std::filesystem::path config = dir / "overlay.toml";
            t.IsTrue(writeBytes(image, makeRawOverlayImage()) &&
                         writeOverlayConfig(config, image, out, false, "image_size = 0x80\nsignature_offset = 4\nsignature_size = 4\n"),
                     "inputs are written");
            t.IsTrue(recompileOverlay(config), "the raw image recompiles to per-function files");
            size_t functionFiles = 0u;
            bool allPrefixed = true;
            bool allNamespaced = true;
            for (const auto &item : std::filesystem::directory_iterator(out))
            {
                const std::string name = item.path().filename().string();
                allPrefixed = allPrefixed && name.rfind("unit_ovl_", 0) == 0;
                if (item.path().extension() == ".cpp" && name != "unit_ovl_overlay.cpp")
                {
                    ++functionFiles;
                    const std::string text = readText(item.path());
                    allNamespaced = allNamespaced && text.find("namespace ps2x_overlay_unit_ovl {") != std::string::npos &&
                                    text.find("#include \"unit_ovl_stubs.h\"") != std::string::npos;
                }
            }
            t.IsTrue(functionFiles >= 2u, "one source per function");
            t.IsTrue(allPrefixed, "every generated file name starts with the overlay name");
            t.IsTrue(allNamespaced, "every function source opens the overlay namespace");
            const std::string registration = readText(out / "unit_ovl_overlay.cpp");
            t.IsTrue(registration.find("0x80u, // image size") != std::string::npos, "configured image size is used");
            t.IsTrue(registration.find("0x4u, // signature offset") != std::string::npos, "configured signature offset is used");
            t.IsTrue(registration.find("0x4f, 0x56, 0x4c, 0x31,") != std::string::npos, "the signature is read at the offset");

            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });

        tc.Run("an ELF input in overlay mode uses its sections", [](TestCase &t)
        {
            const std::filesystem::path dir = uniqueTempDir("ps2recomp-overlay-elf");
            const std::filesystem::path elfPath = dir / "unit.elf";
            const std::filesystem::path out = dir / "out";
            const std::vector<char> raw = makeRawOverlayImage();
            ELFIO::elfio writer;
            writer.create(ELFIO::ELFCLASS32, ELFIO::ELFDATA2LSB);
            writer.set_type(ELFIO::ET_EXEC);
            writer.set_machine(ELFIO::EM_MIPS);
            writer.set_entry(kBase + 0x10u);
            ELFIO::section *head = writer.sections.add(".data");
            head->set_type(ELFIO::SHT_PROGBITS);
            head->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE);
            head->set_address(kBase);
            head->set_data(raw.data(), 0x10u);
            ELFIO::section *text = writer.sections.add(".text");
            text->set_type(ELFIO::SHT_PROGBITS);
            text->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_EXECINSTR);
            text->set_addr_align(4);
            text->set_address(kBase + 0x10u);
            text->set_data(raw.data() + 0x10u, static_cast<ELFIO::Elf_Word>(raw.size() - 0x10u));
            t.IsTrue(writer.save(elfPath.string()), "overlay ELF written");

            const std::filesystem::path config = dir / "overlay.toml";
            {
                std::ofstream file(config);
                file << "[general]\ninput = \"" << elfPath.generic_string() << "\"\noutput = \"" << out.generic_string()
                     << "\"\nsingle_file_output = true\noutput_worker_threads = 1\n\n[overlay]\nname = \"elf_ovl\"\n"
                     << "load_address = 0x400000\nsignature_size = 8\n";
            }
            t.IsTrue(recompileOverlay(config), "the overlay ELF recompiles");
            const std::string registration = readText(out / "elf_ovl_overlay.cpp");
            t.IsTrue(registration.find("0x54, 0x45, 0x53, 0x54, 0x4f, 0x56, 0x4c, 0x31,") != std::string::npos,
                     "the signature is read from the ELF's data section");
            t.IsTrue(registration.find("0x40u, // image size") != std::string::npos, "image size spans the sections");
            t.IsTrue(registration.find("{0x400010u, &") != std::string::npos, "the ELF entry is registered");

            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });

        tc.Run("overlay inputs outside their image are rejected", [](TestCase &t)
        {
            const std::filesystem::path dir = uniqueTempDir("ps2recomp-overlay-reject");
            const std::filesystem::path image = dir / "unit.bin";
            t.IsTrue(writeBytes(image, makeRawOverlayImage()), "image written");
            auto initializes = [&](const std::string &extra, const std::string &tag)
            {
                const std::filesystem::path config = dir / (tag + ".toml");
                writeOverlayConfig(config, image, dir / ("out_" + tag), true, kSignature8 + extra);
                PS2Recompiler recompiler(config.string());
                return recompiler.initialize();
            };
            t.IsTrue(initializes("", "ok"), "the reference configuration initializes");
            t.IsFalse(initializes("image_size = 0x20\n", "small"), "functions beyond image_size are rejected");
            t.IsFalse(initializes("signature_offset = 0x3C\n", "sig"), "a signature past the image end is rejected");
            t.IsFalse(initializes("code_size = 0x100\n", "code"), "a code range past the file end is rejected");
            t.IsFalse(initializes("entry = 0x400004\n", "entry"), "an entry outside the code range is rejected");
            t.IsFalse(initializes("code_size = 0x6\n", "odd"), "a code size that is not a word multiple is rejected");
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        });
    });
}
