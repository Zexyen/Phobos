/*
 * Unit tests for games/ac2/port/save_import.cpp (PS2 card images and .psu files).
 *
 * Build & run:
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -Iengine/host/include -Iengine/runtime/include \
 *       games/ac2/port/save_import.cpp games/ac2/port/test_save_import.cpp \
 *       -o /tmp/test_save_import && /tmp/test_save_import
 *
 * With arguments it imports into that folder: test_save_import <memcard dir>
 */

#include "save_import.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "ps2host/host.h"
#include "ps2host/mc2.h"
#include "ps2host/run.h"

void F_001AE580(lifted::Context&) {}
namespace ps2host {
void Override(u32, GuestFunction, const char*) {}
namespace mc2 {
const std::string& CardDirectory() {
    static const std::string none;
    return none;
}
}  // namespace mc2
}  // namespace ps2host

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<u8>;

int g_failures = 0;
#define EXPECT(x) \
    do { \
        if (!(x)) { \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); \
            ++g_failures; \
        } \
    } while (0)

constexpr u32 kDir = 0x8427, kFile = 0x8497;

void Put(Bytes& b, std::size_t at, u32 value, int size = 4) { std::memcpy(&b[at], &value, std::size_t(size)); }

Bytes MakeEntry(u32 mode, u32 length, u32 cluster, const std::string& name) {
    Bytes e(512);
    Put(e, 0, mode, 2);
    Put(e, 4, length);
    Put(e, 0x10, cluster);
    std::memcpy(&e[0x40], name.data(), name.size());
    return e;
}
void Append(Bytes& to, const Bytes& from) { to.insert(to.end(), from.begin(), from.end()); }
Bytes Pattern(std::size_t size, u8 seed) {
    Bytes b(size);
    for (std::size_t i = 0; i < size; ++i) b[i] = u8(i * 7 + i / 256 + seed);
    return b;
}

Bytes MakePsu(const std::string& name, const Bytes& data, const std::string& other = "icon.sys") {
    Bytes b = MakeEntry(kDir, 4, 0, name);
    Append(b, MakeEntry(kDir, 0, 0, "."));
    Append(b, MakeEntry(kDir, 0, 0, ".."));
    for (const auto& f : {std::make_pair(name, data), std::make_pair(other, Pattern(964, 9))}) {
        Append(b, MakeEntry(kFile, u32(f.second.size()), 0, f.first));
        Append(b, f.second);
        b.resize((b.size() + 511) / 512 * 512);
        const std::size_t padded = (f.second.size() + 1023) / 1024 * 1024, used = (f.second.size() + 511) / 512 * 512;
        b.resize(b.size() + padded - used);
    }
    return b;
}

// A 1 MB card with one save, its data in every other cluster so the FAT has to be followed.
Bytes MakeCard(const std::string& name, const Bytes& data, bool ecc, bool looped = false) {
    constexpr u32 kClusters = 1024, kAlloc = 16;
    Bytes flat(kClusters * 1024);
    std::memcpy(flat.data(), "Sony PS2 Memory Card Format 1.2.0.0", 35);
    Put(flat, 0x28, 512, 2);
    Put(flat, 0x2A, 2, 2);
    Put(flat, 0x30, kClusters);
    Put(flat, 0x34, kAlloc);
    Put(flat, 0x3C, 0);
    Put(flat, 0x50, 8);                                                     // the indirect cluster
    for (u32 i = 0; i < 4; ++i) Put(flat, 8 * 1024 + i * 4, 9 + i);         // the FAT's own clusters
    auto fat = [&](u32 n, u32 value) { Put(flat, 9 * 1024 + n * 4, value); };
    u32 next = 0;
    auto store = [&](const Bytes& bytes) {
        const u32 first = next;
        for (std::size_t at = 0; at < bytes.size(); at += 1024, next += 2) {
            std::memcpy(&flat[(kAlloc + next) * 1024], &bytes[at], std::min<std::size_t>(1024, bytes.size() - at));
            fat(next, at + 1024 < bytes.size() ? 0x80000000u | (next + 2) : 0xFFFFFFFFu);
        }
        return first;
    };
    // The root comes first, so where the rest lands is worked out before it's stored.
    Bytes root = MakeEntry(kDir, 3, 0, ".");
    Append(root, MakeEntry(kDir, 0, 0, ".."));
    Append(root, MakeEntry(kDir, 4, 4, name));
    store(root);
    Bytes list = MakeEntry(kDir, 0, 0, ".");
    Append(list, MakeEntry(kDir, 0, 0, ".."));
    const u32 data_at = 8, icon_at = data_at + u32((data.size() + 1023) / 1024) * 2;
    Append(list, MakeEntry(kFile, u32(data.size()), data_at, name));
    Append(list, MakeEntry(kFile, 964, icon_at, "icon.sys"));
    EXPECT(store(list) == 4);
    EXPECT(store(data) == data_at);
    EXPECT(store(Pattern(964, 9)) == icon_at);
    if (looped) fat(data_at, 0x80000000u | 5000u);
    if (!ecc) return flat;
    Bytes out;
    for (std::size_t at = 0; at < flat.size(); at += 512) {
        out.insert(out.end(), flat.begin() + std::ptrdiff_t(at), flat.begin() + std::ptrdiff_t(at + 512));
        out.insert(out.end(), 16, 0xEE);
    }
    return out;
}

void Write(const fs::path& path, const Bytes& b) {
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
}
Bytes Read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), {});
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        std::printf("%d added\n", ac2::ImportSaves(fs::u8path(argv[1])));
        return 0;
    }
    const fs::path base = fs::temp_directory_path() / "ac2-test-save-import";
    fs::remove_all(base);
    int made = 0;
    auto fresh = [&] {
        const fs::path card = base / std::to_string(++made) / "memcard";
        fs::create_directories(card);
        return card;
    };
    const std::string s0 = "BASLUS-20014S00", s1 = "BASLUS-20014S01";
    const Bytes data = Pattern(29792, 1), other = Pattern(29792, 2);

    // Every format gives back the same files, and the original leaves memcard/ but isn't lost.
    int kind = 0;
    for (const Bytes& input : {MakePsu(s0, data), MakeCard(s0, data, true), MakeCard(s0, data, false)}) {
        const fs::path card = fresh();
        const std::string name = kind++ ? "old.mcd" : s0;       // a .psu renamed to the save's own name works too
        if (name == s0) fs::create_directories(card / s1);      // (another save next to it)
        Write(card / name, input);
        if (name == s0) {
            // The file sits where the save's folder would go, so the save takes another slot.
            EXPECT(ac2::ImportSaves(card) == 1);
            EXPECT(Read(card / "BASLUS-20014S02" / "BASLUS-20014S02") == data);
        } else {
            EXPECT(ac2::ImportSaves(card) == 1);
            EXPECT(Read(card / s0 / s0) == data);
            EXPECT(Read(card / s0 / "icon.sys") == Pattern(964, 9));
        }
        EXPECT(!fs::is_regular_file(card / name));
        EXPECT(Read(card.parent_path() / "memcard-imported" / name) == input);
        EXPECT(ac2::ImportSaves(card) == 0);
    }

    // A save that's already there stays, and the same save isn't added twice.
    {
        const fs::path card = fresh();
        fs::create_directories(card / s0);
        Write(card / s0 / s0, other);
        Write(card / "a.psu", MakePsu(s0, data));
        EXPECT(ac2::ImportSaves(card) == 1);
        EXPECT(Read(card / s0 / s0) == other);
        EXPECT(Read(card / s1 / s1) == data);
        Write(card / "a.psu", MakePsu(s0, data));
        EXPECT(ac2::ImportSaves(card) == 0);
        EXPECT(!fs::exists(card / "BASLUS-20014S02"));
        EXPECT(fs::exists(card.parent_path() / "memcard-imported" / "a-2.psu"));
        for (char n = '2'; n <= '7'; ++n) fs::create_directories(card / (std::string("BASLUS-20014S0") + n));
        Write(card / "b.psu", MakePsu(s0, Pattern(100, 3)));
        EXPECT(ac2::ImportSaves(card) == 0);
    }

    // Other games' saves, damaged files and names that try to leave the folder add nothing.
    for (const Bytes& bad : {MakePsu("BASLUS-20435S00", data), MakePsu("BASLUS-20014S09", data), MakePsu(s0, data, "../evil"),
                             MakeCard(s0, data, true, true), Bytes{}}) {
        const fs::path card = fresh();
        Write(card / "x.psu", bad);
        EXPECT(ac2::ImportSaves(card) == 0);
        EXPECT(fs::is_empty(card) || bad.empty());
        EXPECT(!fs::exists(card.parent_path() / "evil") && !fs::exists(card / "evil"));
    }
    // Cut short anywhere, neither format may read past its end.
    for (const Bytes& whole : {MakePsu(s0, data), MakeCard(s0, data, true)})
        for (std::size_t size = 0; size < whole.size(); size += whole.size() / 23 + 1) {
            const fs::path card = fresh();
            Write(card / "x.mcd", Bytes(whole.begin(), whole.begin() + std::ptrdiff_t(size)));
            EXPECT(ac2::ImportSaves(card) == 0);
        }
    // A file that isn't a card or a .psu is left alone.
    {
        const fs::path card = fresh();
        Write(card / "notes.txt", Pattern(3000, 5));
        EXPECT(ac2::ImportSaves(card) == 0);
        EXPECT(fs::exists(card / "notes.txt"));
    }

    fs::remove_all(base);
    if (g_failures) {
        std::fprintf(stderr, "test_save_import: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("test_save_import: all tests passed\n");
    return 0;
}
