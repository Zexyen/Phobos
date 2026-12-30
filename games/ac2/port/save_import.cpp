/*
 * Armored Core 2: PS2 save import (see save_import.h).
 *
 * A .psu is a run of 512-byte directory entries, each file's data padded to
 * 1 KB. A card image is the PS2's own file system: a superblock, a two-level
 * FAT and the same 512-byte entries. Images come with or without the 16 spare
 * (ECC) bytes after each 512-byte page.
 */

#include "save_import.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include "ps2host/host.h"
#include "ps2host/mc2.h"
#include "ps2host/run.h"

extern void F_001AE580(lifted::Context& c);

namespace ac2 {
namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<u8>;

constexpr u32 kAddrCardPoll = 0x001AE580u;
constexpr std::size_t kEntry = 512;
constexpr std::uintmax_t kMaxInput = 80u << 20;     // a 64 MB card with its ECC, and some room
constexpr u32 kDirectory = 0x20, kFile = 0x10, kExists = 0x8000;
constexpr char kMagic[] = "Sony PS2 Memory Card Format ";

struct SaveFile {
    std::string name;
    Bytes data;
};
struct Save {
    std::string name;
    std::vector<SaveFile> files;
};

struct Entry {
    u32 mode = 0, length = 0, cluster = 0;
    std::string name;
};

u32 Get(const Bytes& b, std::size_t at, int size) {
    u32 value = 0;
    if (at <= b.size() && std::size_t(size) <= b.size() - at) std::memcpy(&value, &b[at], std::size_t(size));
    return value;
}

bool ReadEntry(const Bytes& b, std::size_t at, Entry* e) {
    if (at > b.size() || b.size() - at < kEntry) return false;
    e->mode = Get(b, at, 2);
    e->length = Get(b, at + 4, 4);
    e->cluster = Get(b, at + 0x10, 4);
    const char* name = reinterpret_cast<const char*>(&b[at + 0x40]);
    e->name.assign(name, std::find(name, name + 32, '\0'));
    return true;
}

// The game lists slots 00 to 07 for saves (S) and emblems (E) and nothing else.
bool IsOurs(const std::string& name) {
    return name.size() == 15 && name.compare(0, 12, "BASLUS-20014") == 0 && (name[12] == 'S' || name[12] == 'E') &&
           name[13] == '0' && name[14] >= '0' && name[14] <= '7';
}

// The names come out of someone else's file, so nothing that could be a path.
bool SafeName(const std::string& name) {
    return !name.empty() && name[0] != '.' && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '-' ||
               c == '_';
    });
}

// A save is only worth keeping with its data file, which has the save's name.
bool Complete(const Save& save) {
    return std::any_of(save.files.begin(), save.files.end(),
                       [&](const SaveFile& f) { return f.name == save.name && !f.data.empty(); }) &&
           std::all_of(save.files.begin(), save.files.end(), [](const SaveFile& f) { return SafeName(f.name); });
}

bool IsPsu(const Bytes& b) {
    Entry root, dot;
    return ReadEntry(b, 0, &root) && ReadEntry(b, kEntry, &dot) && (root.mode & (kExists | kDirectory)) == (kExists | kDirectory) &&
           dot.name == "." && (dot.mode & kDirectory);
}

bool ReadPsu(const Bytes& b, std::vector<Save>* saves) {
    Entry root;
    if (!ReadEntry(b, 0, &root)) return false;
    Save save{root.name, {}};
    std::size_t at = kEntry;
    for (u32 i = 0; i < root.length; ++i) {
        Entry e;
        if (!ReadEntry(b, at, &e)) return false;
        at += kEntry;
        if (!(e.mode & kFile)) continue;
        if (e.length > b.size() - at) return false;
        save.files.push_back({e.name, Bytes(b.begin() + std::ptrdiff_t(at), b.begin() + std::ptrdiff_t(at + e.length))});
        at = std::min(b.size(), at + (std::size_t(e.length) + 1023) / 1024 * 1024);
    }
    if (IsOurs(save.name)) saves->push_back(std::move(save));
    return true;
}

class CardImage {
public:
    explicit CardImage(const Bytes& image) : b_(image) {
        page_ = Get(b_, 0x28, 2);
        const u32 pages = Get(b_, 0x2A, 2);
        clusters_ = Get(b_, 0x30, 4);
        alloc_ = Get(b_, 0x34, 4);
        root_ = Get(b_, 0x3C, 4);
        if (page_ != 512 || pages != 2 || !clusters_ || clusters_ > 65536) return;
        pages_ = pages;
        const u64 count = u64(clusters_) * pages_;
        // shortcut: the ECC bytes are skipped, not checked. The game's own checksum
        // catches a bad save, so correct them here if real cards turn out to need it.
        if (b_.size() >= count * (page_ + 16)) stride_ = page_ + 16;
        else if (b_.size() >= count * page_) stride_ = page_;
    }
    bool Valid() const { return stride_ != 0; }

    bool Read(std::vector<Save>* saves) const {
        Bytes root;
        Entry dot;
        if (!Chain(root_, 1024, &root) || !ReadEntry(root, 0, &dot) || !Directory(root_, dot.length, &root)) return false;
        bool whole = true;
        for (std::size_t at = 0; at < root.size(); at += kEntry) {
            Entry e;
            if (!ReadEntry(root, at, &e)) break;
            if ((e.mode & (kExists | kDirectory)) != (kExists | kDirectory) || !IsOurs(e.name)) continue;
            Save save{e.name, {}};
            Bytes list;
            bool ok = Directory(e.cluster, e.length, &list);
            for (std::size_t f = 0; ok && f < list.size(); f += kEntry) {
                Entry file;
                if (!ReadEntry(list, f, &file)) break;
                if ((file.mode & (kExists | kFile)) != (kExists | kFile)) continue;
                SaveFile out{file.name, {}};
                ok = Chain(file.cluster, file.length, &out.data);
                save.files.push_back(std::move(out));
            }
            if (ok) saves->push_back(std::move(save));
            else whole = false;
        }
        return whole;
    }

private:
    bool Cluster(u32 n, Bytes* out) const {
        if (n >= clusters_) return false;
        for (u32 p = 0; p < pages_; ++p) {
            const std::size_t at = (std::size_t(n) * pages_ + p) * stride_;
            out->insert(out->end(), b_.begin() + std::ptrdiff_t(at), b_.begin() + std::ptrdiff_t(at + page_));
        }
        return true;
    }
    bool Word(u32 cluster, u32 index, u32* out) const {
        if (cluster >= clusters_) return false;
        const std::size_t page = std::size_t(cluster) * pages_ + index * 4 / page_;
        *out = Get(b_, page * stride_ + index * 4 % page_, 4);
        return true;
    }
    // The FAT's entry for a cluster, through the superblock's list of indirect clusters.
    bool Next(u32 n, u32* out) const {
        constexpr u32 kWords = 256;     // in a 1 KB cluster
        const u32 indirect = n / kWords;
        if (indirect / kWords >= 32) return false;
        u32 fat = 0;
        return Word(Get(b_, 0x50 + indirect / kWords * 4, 4), indirect % kWords, &fat) && Word(fat, n % kWords, out);
    }
    bool Directory(u32 first, u32 entries, Bytes* out) const {
        return entries <= clusters_ * 2 && Chain(first, entries * u32(kEntry), out);
    }
    // `size` bytes from the chain that starts at `first`. The size bounds the walk, so a looped FAT ends.
    bool Chain(u32 first, u32 size, Bytes* out) const {
        out->clear();
        if (u64(size) > u64(clusters_) * 1024) return false;
        for (u32 n = first; out->size() < size;) {
            if (n >= clusters_ || !Cluster(alloc_ + n, out)) return false;
            if (out->size() >= size) break;
            u32 next = 0;
            if (!Next(n, &next) || next == 0xFFFFFFFFu || !(next & 0x80000000u)) return false;
            n = next & 0x7FFFFFFFu;
        }
        out->resize(size);
        return true;
    }

    const Bytes& b_;
    u32 page_ = 0, pages_ = 0, clusters_ = 0, alloc_ = 0, root_ = 0;
    std::size_t stride_ = 0;
};

bool ReadFile(const fs::path& path, Bytes* out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out->assign(std::istreambuf_iterator<char>(in), {});
    return !in.bad();
}

const Bytes& Data(const Save& save) {
    return std::find_if(save.files.begin(), save.files.end(), [&](const SaveFile& f) { return f.name == save.name; })->data;
}

enum class Added { kYes, kAlready, kFull, kFailed };

// Puts the save in its own slot, or the first free one, as a new game made in the port is usually in 00 too.
Added Add(const fs::path& card, const Save& save, std::string* as) {
    std::error_code ec;
    std::string slot = fs::exists(card / save.name, ec) ? "" : save.name;
    for (char n = '0'; n <= '7'; ++n) {
        const std::string name = save.name.substr(0, 14) + n;
        if (!fs::exists(card / name, ec)) {
            if (slot.empty()) slot = name;
            continue;
        }
        Bytes there;
        if (ReadFile(card / name / name, &there) && there == Data(save)) {
            *as = name;
            return Added::kAlready;
        }
    }
    if (slot.empty()) return Added::kFull;
    // Written under a name the game doesn't look for, so a half-written save never shows up.
    const fs::path part = card / ("importing-" + slot);
    fs::remove_all(part, ec);
    if (!fs::create_directories(part, ec)) return Added::kFailed;
    bool ok = true;
    for (const SaveFile& f : save.files) {
        std::ofstream out(part / (f.name == save.name ? slot : f.name), std::ios::binary);
        out.write(reinterpret_cast<const char*>(f.data.data()), std::streamsize(f.data.size()));
        out.close();
        ok = ok && !out.fail();
    }
    if (ok) {
        fs::rename(part, card / slot, ec);
        ok = !ec;
    }
    if (!ok) {
        fs::remove_all(part, ec);
        return Added::kFailed;
    }
    *as = slot;
    return Added::kYes;
}

// Out of the card's folder, as the port counts every file in there as used space and an 8 MB image fills it.
void SetAside(const fs::path& card, const fs::path& file) {
    std::error_code ec;
    const fs::path done = card.parent_path() / (card.filename().u8string() + "-imported");
    fs::create_directories(done, ec);
    fs::path to = done / file.filename();
    for (int n = 2; fs::exists(to, ec); ++n)
        to = done / fs::u8path(file.stem().u8string() + "-" + std::to_string(n) + file.extension().u8string());
    fs::rename(file, to, ec);
    if (ec) std::fprintf(stderr, "[import] couldn't move %s out of memcard: %s\n", file.filename().u8string().c_str(), ec.message().c_str());
}

void CardPollOverride(lifted::Context& c) {
    static bool done = false;
    if (!done) {
        done = true;
        if (!ps2host::mc2::CardDirectory().empty()) ImportSaves(fs::u8path(ps2host::mc2::CardDirectory()));
    }
    F_001AE580(c);
}

}  // namespace

int ImportSaves(const fs::path& folder) {
    std::error_code ec;
    fs::path card = fs::absolute(folder, ec);
    if (card.filename().empty()) card = card.parent_path();     // "memcard/"
    std::vector<fs::path> inputs;
    for (fs::directory_iterator it(card, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code skip;
        if (it->is_regular_file(skip) && it->file_size(skip) <= kMaxInput) inputs.push_back(it->path());
    }
    std::sort(inputs.begin(), inputs.end());
    int added = 0;
    for (const fs::path& input : inputs) {
        const std::string file = input.filename().u8string();
        Bytes bytes;
        if (!ReadFile(input, &bytes)) continue;
        std::vector<Save> saves;
        bool whole = false;
        if (bytes.size() > 0x150 && std::memcmp(bytes.data(), kMagic, sizeof kMagic - 1) == 0) {
            const CardImage image(bytes);
            whole = image.Valid() && image.Read(&saves);
        } else if (IsPsu(bytes)) {
            whole = ReadPsu(bytes, &saves);
        } else {
            continue;       // not ours to touch
        }
        bool keep = false;
        if (!whole) std::fprintf(stderr, "[import] %s is damaged, some of it couldn't be read\n", file.c_str());
        else if (saves.empty()) std::fprintf(stderr, "[import] %s has no Armored Core 2 (USA) saves\n", file.c_str());
        for (const Save& save : saves) {
            std::string as;
            if (!Complete(save)) {
                std::fprintf(stderr, "[import] %s: %s is incomplete, skipped\n", file.c_str(), save.name.c_str());
                continue;
            }
            switch (Add(card, save, &as)) {
                case Added::kYes:
                    ++added;
                    std::fprintf(stderr, "[import] %s: added %s as %s\n", file.c_str(), save.name.c_str(), as.c_str());
                    break;
                case Added::kAlready:
                    std::fprintf(stderr, "[import] %s: %s is already here as %s\n", file.c_str(), save.name.c_str(), as.c_str());
                    break;
                case Added::kFull:
                    std::fprintf(stderr, "[import] %s: no free slot for %s, the game only shows 8\n", file.c_str(), save.name.c_str());
                    break;
                case Added::kFailed:
                    keep = true;    // a full disk, say, so try again next time
                    std::fprintf(stderr, "[import] %s: couldn't write %s\n", file.c_str(), save.name.c_str());
                    break;
            }
        }
        if (!keep) SetAside(card, input);
    }
    return added;
}

void RegisterSaveImport() {
    ps2host::Override(kAddrCardPoll, CardPollOverride, "PS2 save import: unpack card images and .psu files in memcard/");
}

}  // namespace ac2
