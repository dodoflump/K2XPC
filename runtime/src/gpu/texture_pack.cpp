// Texture packs (docs/TEXTURE_PACKS.md): pictures from files in the place of the game's textures, and the game's textures written to files, which is what packs are made from.
// The game's memory and its files are never changed: bind_texture (state.cpp) only takes another image. Everything here runs on the thread of the queue, apart from the reader.
#include "memory.h"
#include "pipeline.h"
#include "watch.h"
#include "../port_settings.h"
#include "../services.h"
#include "../runtime.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#define NOMINMAX
#include <windows.h>

namespace rsx {
namespace fs = std::filesystem;
static std::string text(const fs::path& p) { const auto s = p.u8string(); return std::string(s.begin(), s.end()); } // string() fails on names that the system's code page lacks
static bool wanted(const TexDesc& d) { return !d.cube && d.dim == 2 && d.d == 1 && !d.order; }
static std::string picture_name(u64 top, const TexDesc& d) { char n[64]; snprintf(n, sizeof n, "%016llX_%ux%u_%02X", (unsigned long long)top, d.w, d.h, d.fmt); return n; }
// The hash in the names of the files, version 1. Files made with it are on players' disks, so it has to stay as it is, whatever becomes of hash_bytes, which it was taken from. docs/TEXTURE_PACKS.md describes it, with an example.
static u64 name_hash(const std::vector<u8>& b) {
    size_t n = b.size(); const u8* p = b.data(); u64 h[4] = { n, n ^ 0x9E3779B97F4A7C15ull, n * 3, ~(u64)n }; auto mix = [](u64 a, u64 c) { unsigned long long hi; const u64 lo = _umul128(a ^ 0xA0761D6478BD642Full, c ^ 0xE7037ED1A0B428DBull, &hi); return lo ^ hi; };
    for (; n; ) { u8 t[64]{}; const size_t k = std::min<size_t>(n, 64); memcpy(t, p, k); p += k; n -= k; for (int i = 0; i < 4; i++) { u64 v[2]; memcpy(v, t + i * 16, 16); h[i] = mix(h[i] ^ v[0], v[1]) + i; } } return mix(h[0] ^ h[1], h[2] ^ h[3]) ^ h[3];
}
struct Key { u64 hash; u32 size, rest; }; static u64 key_of(u64 hash, const TexDesc& d, u32 more = 0) { const Key k{ hash, (u32)d.w << 16 | d.h, (u32)d.fmt << 16 | (u32)d.levels << 8 | (u32)d.linear << 1 | more }; return hash_bytes(&k, sizeof k); }

// ---- writing the game's textures. KZ_TEX_DUMP=folder: each texture a draw reads, once, as HASH_WIDTHxHEIGHT_FORMAT.dds, the name a pack's picture for it has; textures.csv lists them and says which are read as
// colours (srgb 1) and which as numbers (normals, masks). Left out: what fits in a KB (light probes), cube and volume textures, depth, and what changes all the time. Slow: the game waits for the files.
bool texture_dump_on() { static const bool on = [] { const char* e = getenv("KZ_TEX_DUMP"); return e && *e; }(); return on; }
void texture_dump(const TexDesc& d, bool colour) {
    u64 hash; if (!wanted(d) || format_of(d.fmt)->depth || !texture_known(d, hash)) return; static std::unordered_map<u64, bool> met; const u64 k = key_of(hash, d, colour); if (met.count(k)) return;
    std::vector<std::vector<u8>> levels; if (!texture_levels(d, hash, d.levels, levels)) return; met[k] = true; const std::string dir = getenv("KZ_TEX_DUMP"), name = picture_name(name_hash(levels[0]), d);
    const u32 four = d.fmt == 0x86 ? 0x31545844u : d.fmt == 0x87 ? 0x33545844u : d.fmt == 0x88 ? 0x35545844u : 0; const bool plain = d.fmt == 0x85 || d.fmt == 0x9E; bool saved = false; // DXT1, DXT3, DXT5; or B, G, R, A bytes
    if (four || plain) {
        u32 h[32]{ 0x20534444, 124, 0x1007u | (d.levels > 1 ? 0x20000u : 0) | (four ? 0x80000u : 8u), d.h, d.w, four ? (u32)levels[0].size() : d.w * 4u, 0, d.levels }; h[19] = 32; h[27] = 0x1000 | (d.levels > 1 ? 0x400008 : 0);
        if (four) { h[20] = 4; h[21] = four; } else { h[20] = 0x41; h[22] = 32; h[23] = 0xFF0000; h[24] = 0xFF00; h[25] = 0xFF; h[26] = 0xFF000000; }
        static std::unordered_map<std::string, u32> most; u32& had = most[name]; // met with fewer levels and later with all of them: the file with more stays
        if (had < d.levels) if (FILE* o = fopen((dir + "/" + name + ".dds").c_str(), "wb")) { saved = fwrite(h, 1, sizeof h, o) == sizeof h; for (auto& l : levels) saved &= fwrite(l.data(), 1, l.size(), o) == l.size(); saved &= !fclose(o); if (saved) had = d.levels; }
    }
    static FILE* const list = [&] { FILE* o = fopen((dir + "/textures.csv").c_str(), "wb"); if (o) fputs("name,width,height,format,levels,srgb,saved\n", o); else kz_log("textures: cannot write into %s", dir.c_str()); return o; }();
    if (list) { fprintf(list, "%s,%u,%u,%02X,%u,%u,%u\n", name.c_str(), d.w, d.h, d.fmt, d.levels, colour, saved); fflush(list); }
}

// ---- showing a pack: the folder in userdata/texture_packs that TEXTURE PACK (GRAPHICS) names, or KZ_TEX_PACK=folder. A file has the name of the texture it replaces and holds BC1, BC2, BC3, BC7 or B8G8R8A8, whatever the texture itself is, at 1, 2, 4 or 8 times its width and height.
// The reader, a thread of its own, loads and checks a file when its texture is first met; until it is there the game's own texture shows. Once per frame the finished ones are handed to the card, no more than PER_FRAME
// bytes of them. What a pack may take on the card has a limit (pack_limit): then pictures that were not drawn for a while go, and when all are in use, the game's own stay.
struct File { std::vector<u8> bytes; u32 start = 0, w = 0, h = 0; VkFormat fmt = VK_FORMAT_UNDEFINED; std::vector<u32> sizes; u32 total = 0; VkDeviceSize need = 0; }; // total: in the ring; need: on the card, as the driver says
static ImageDesc desc_of(const File& f) { return { f.fmt, f.w, f.h, 1, (u32)f.sizes.size(), 1, 1, false, true, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT }; }
struct Picture { fs::path path; enum { ABSENT, READING, SHOWN, BAD } state = ABSENT; Image* image = nullptr; u64 not_before = 0; }; // not_before: a batch; there was no room
struct Pack { std::unordered_map<std::string, Picture> pictures; std::unordered_map<u64, Picture*> of_texture; };
struct Job { u64 opening; Picture* p; /* only valid while this is the opening */ fs::path path; u32 w, h; std::unique_ptr<File> file; };
static constexpr u64 PER_FRAME = 24ull << 20, AHEAD = 192ull << 20, LARGEST = 88ull << 20; // AHEAD: read, but not on the card yet. LARGEST: an upload of one picture has to fit in the ring (ring_room)
static std::unique_ptr<Pack> pack; static u64 opening; /* counts up with every choice: what was read for an earlier one is thrown away */ static u32 under_way; /* asked and not back yet */ static u64 pack_bytes, pack_going; static u32 pack_count, said; // bytes on the card; pack_going: those of them that go as soon as the card is done with them
static std::mutex reader_lock; static std::condition_variable reader_cv; static std::deque<Job> asked, done; static u64 done_bytes;

static const char* file_read(const fs::path& path, u32 w, u32 h, File& f) { // null, or what is wrong with it
    std::error_code ec; const u64 all = fs::file_size(path, ec); std::ifstream in(path, std::ios::binary); if (ec || !in) return "it cannot be opened"; if (all < 128 || all > LARGEST) return "its length";
    f.bytes.resize((size_t)all); if (!in.read((char*)f.bytes.data(), (std::streamsize)all)) return "it cannot be read";
    u32 head[37]{}; memcpy(head, f.bytes.data(), std::min<size_t>(sizeof head, f.bytes.size())); const u32 four = head[20] & 4 ? head[21] : 0, dx = four == 0x30315844 ? head[32] : 0; f.start = dx ? 148 : 128; if (head[0] != 0x20534444) return "it is not a DDS file"; if (head[1] != 124 || head[19] != 32) return "its header";
    if (head[28] & 0x20FE00 || (head[2] & 0x800000 && head[6] > 1) || (dx && (head[33] != 3 || head[34] & 4 || head[35] != 1))) return "it is not a single flat picture"; /* a cube, a volume or several */ u32 unit = 16, dim = 4;
    if (four == 0x31545844 || dx == 71 || dx == 72) f.fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK, unit = 8; else if (four == 0x33545844 || dx == 74 || dx == 75) f.fmt = VK_FORMAT_BC2_UNORM_BLOCK; else if (four == 0x35545844 || dx == 77 || dx == 78) f.fmt = VK_FORMAT_BC3_UNORM_BLOCK;
    else if (dx == 98 || dx == 99) f.fmt = VK_FORMAT_BC7_UNORM_BLOCK; else if (dx == 87 || dx == 91 || (!four && (head[20] & 0x41) == 0x41 && head[22] == 32 && head[23] == 0xFF0000 && head[24] == 0xFF00 && head[25] == 0xFF && head[26] == 0xFF000000)) f.fmt = VK_FORMAT_B8G8R8A8_UNORM, unit = 4, dim = 1; else return "its format is none of BC1, BC2, BC3, BC7 and B8G8R8A8";
    if (f.fmt != VK_FORMAT_B8G8R8A8_UNORM) { VkFormatProperties p; vkGetPhysicalDeviceFormatProperties(vk.phys, f.fmt, &p); if (!(p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return "the graphics card cannot read its format"; }
    f.w = head[4]; f.h = head[3]; const u32 times = f.w / w, levels = std::max(head[7], 1u); if (f.w != w * times || f.h != h * times || (times != 1 && times != 2 && times != 4 && times != 8) || f.w > 8192 || f.h > 8192) return "its size is not 1, 2, 4 or 8 times the texture's";
    if (levels > 32u - __builtin_clz(std::max(f.w, f.h))) return "it has too many levels"; u64 inside = f.start, room = 0;
    for (u32 l = 0; l < levels; l++) { const u32 n = (std::max(f.w >> l, 1u) + dim - 1) / dim * ((std::max(f.h >> l, 1u) + dim - 1) / dim) * unit; f.sizes.push_back(n); inside += n; room += (n + 15) & ~15u; }
    if (inside != f.bytes.size()) return "it is shorter or longer than its levels"; if (room > LARGEST) return "its length"; f.total = (u32)room; image_create(desc_of(f), true, &f.need); if (!f.need) f.need = room; /* no memory just now: picture_show tries again */ return nullptr;
}
static void reader() {
    SetThreadDescription(GetCurrentThread(), L"texture pack"); SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (std::unique_lock l(reader_lock);;) {
        reader_cv.wait(l, [] { return !asked.empty() && done_bytes < AHEAD; }); Job j = std::move(asked.front()); asked.pop_front(); l.unlock();
        j.file = std::make_unique<File>(); if (const char* why = file_read(j.path, j.w, j.h, *j.file)) { kz_log("textures: %s is left out: %s", text(j.path).c_str(), why); j.file.reset(); }
        l.lock(); if (j.file) done_bytes += j.file->bytes.size(); done.push_back(std::move(j));
    }
}
static u64 pack_limit() { // a quarter of the card's memory, or KZ_TEX_PACK_MB
    static const u64 n = []() -> u64 { if (const char* e = getenv("KZ_TEX_PACK_MB")) return strtoull(e, nullptr, 10) << 20; u64 most = 0; for (u32 i = 0; i < vk.mem.memoryHeapCount; i++) if (vk.mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) most = std::max<u64>(most, vk.mem.memoryHeaps[i].size); return most / 4; }(); return n;
}
static u64 card_free() { // what the driver has left for this program, where it says so: the card may be full of other things
    static const bool told = [] { u32 n = 0; vkEnumerateDeviceExtensionProperties(vk.phys, nullptr, &n, nullptr); std::vector<VkExtensionProperties> e(n); vkEnumerateDeviceExtensionProperties(vk.phys, nullptr, &n, e.data()); for (auto& x : e) if (!strcmp(x.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) return true; return false; }();
    if (!told) return ~0ull; VkPhysicalDeviceMemoryBudgetPropertiesEXT b{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT }; VkPhysicalDeviceMemoryProperties2 m{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b }; vkGetPhysicalDeviceMemoryProperties2(vk.phys, &m);
    u64 most = 0, left = 0; for (u32 i = 0; i < m.memoryProperties.memoryHeapCount; i++) if (m.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT && m.memoryProperties.memoryHeaps[i].size > most) { most = m.memoryProperties.memoryHeaps[i].size; left = b.heapBudget[i] - std::min(b.heapBudget[i], b.heapUsage[i]); } return left;
}
static void picture_drop(Picture& p) { const u64 n = p.image->mem.size; pack_going += n; image_release(p.image); release_later([n] { pack_bytes -= n; pack_going -= n; }); p.image = nullptr; p.state = Picture::ABSENT; pack_count--; texture_epoch++; }
enum Room { YES, WAIT, NO }; static Room room_for(u64 bytes) { // WAIT: what was not drawn for a while is on its way out
    static constexpr u64 BLOCK = 64ull << 20, SPARE = 512ull << 20; /* BLOCK: the least that is taken from the driver at once, and one more is kept in advance (mem_take) */ const u64 limit = pack_limit(); if (bytes > limit) return NO; if (pack_bytes + bytes <= limit && card_free() >= std::max(bytes, BLOCK) + BLOCK + SPARE) return YES; if (pack_going) return WAIT;
    std::vector<Picture*> old; for (auto& [n, p] : pack->pictures) if (p.state == Picture::SHOWN && p.image->last_batch + 800 < cur->id) old.push_back(&p); std::sort(old.begin(), old.end(), [](auto* a, auto* b) { return a->image->last_batch < b->image->last_batch; });
    for (auto* p : old) { picture_drop(*p); if (pack_going >= bytes) break; } return pack_going ? WAIT : NO;
}
static bool picture_show(Picture& p, const File& f) {
    p.image = image_create(desc_of(f), true); if (!p.image) return false;
    ring_room((u64)f.total + 64, 0); RingPtr r = ring_alloc(f.total, 16); std::vector<VkBufferImageCopy> rg; const u8* src = f.bytes.data() + f.start; u32 at = 0;
    for (u32 l = 0; l < f.sizes.size(); l++) { memcpy(r.p + at, src, f.sizes[l]); VkBufferImageCopy c{}; c.bufferOffset = r.off + at; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1 }; c.imageExtent = { std::max(f.w >> l, 1u), std::max(f.h >> l, 1u), 1 }; rg.push_back(c); src += f.sizes[l]; at += (f.sizes[l] + 15) & ~15u; }
    pre_upload(p.image, std::move(rg)); p.image->last_batch = cur->id; p.state = Picture::SHOWN; pack_bytes += p.image->mem.size; pack_count++; return true;
}
static void pack_open(const fs::path& dir) { // always from nothing, also the one that was open before: files may have been added, changed or taken away
    opening++; { std::lock_guard g(reader_lock); under_way -= (u32)asked.size(); asked.clear(); }
    if (pack) { kz_log("textures: %u pictures of the last pack were on the card, %llu MB", pack_count, (unsigned long long)((pack_bytes - pack_going) >> 20)); for (auto& [n, p] : pack->pictures) if (p.state == Picture::SHOWN) picture_drop(p); pack.reset(); said = 0; } texture_epoch++; if (dir.empty()) { kz_log("textures: the game's own"); return; }
    pack = std::make_unique<Pack>(); std::error_code ec; for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) { const auto& x = *it; std::string e = text(x.path().extension()); for (char& c : e) c = (char)tolower((u8)c); if (std::error_code no; e != ".dds" || !x.is_regular_file(no)) continue; std::string n = text(x.path().stem()); for (char& c : n) c = (char)toupper((u8)c); auto& p = pack->pictures[n]; if (p.path.empty() || x.path() < p.path) p.path = x.path(); /* Linux: names that differ only in capitals */ }
    if (ec) kz_log("textures: %s cannot be read to its end: %s", text(dir).c_str(), ec.message().c_str());
    kz_log("textures: %zu files in %s, at most %llu MB of them on the card", pack->pictures.size(), text(dir).c_str(), (unsigned long long)(pack_limit() >> 20)); static bool started = false; if (!started) { started = true; std::thread(reader).detach(); }
}
static int name_id(const std::string& n) { return (int)(hash_bytes(n.data(), n.size()) & 0x7FFFFFFF) | 1; }
}
std::vector<TexturePackName> texture_packs() { std::vector<TexturePackName> l; std::error_code ec, no; for (std::filesystem::directory_iterator it(fs_user_root() / "texture_packs", ec), end; !ec && it != end; it.increment(ec)) if (const auto& x = *it; x.is_directory(no)) { const std::string n = rsx::text(x.path().filename()); l.push_back({ rsx::name_id(n), n }); } std::sort(l.begin(), l.end(), [](auto& a, auto& b) { return a.name < b.name; });
    for (size_t i = 1; i < l.size(); i++) for (size_t k = 0; k < i; k++) if (l[k].id == l[i].id) { l[i].id = (int)(((u32)l[i].id + 2) & 0x7FFFFFFF); k = (size_t)-1; } return l; } // two names with the same number: the later one takes the next
namespace rsx {
static void pack_choose() { // the player changed TEXTURE PACK, or the first frame
    static const char* const given = getenv("KZ_TEX_PACK"); static int shown = 0; static bool first = true; if (given && *given) { if (first) pack_open(given); first = false; return; }
    const int want = gfx_now(GFX_TEXTURES); if (want == shown) return; shown = want; fs::path dir; if (want) for (auto& p : texture_packs()) if (p.id == want) dir = fs_user_root() / "texture_packs" / fs::path(std::u8string(p.name.begin(), p.name.end())); pack_open(dir);
}
bool texture_pack_on() { return pack != nullptr; }
void texture_pack_tick() { // once per frame
    pack_choose(); if (!under_way) return; u64 sent = 0; static u64 full = 0; // full: the opening for which it was said
    for (int k = 0; k < 16; k++) {
        Job j; { std::lock_guard g(reader_lock); if (done.empty()) break; const File* f = done.front().file.get(); if (f && sent && sent + f->total > PER_FRAME) break; // a larger one goes alone
            if (f && done.front().opening == opening && room_for(f->need) == WAIT) break; j = std::move(done.front()); done.pop_front(); if (j.file) done_bytes -= j.file->bytes.size(); } reader_cv.notify_one(); under_way--; if (j.opening != opening) continue;
        if (!j.file) { j.p->state = Picture::BAD; continue; }
        if (room_for(j.file->need) != YES || !picture_show(*j.p, *j.file)) { j.p->state = Picture::ABSENT; j.p->not_before = cur->id + 4000; if (full != opening) { full = opening; kz_log("textures: no more room for the pack on the card (%llu MB used); the game's own are shown for the rest", (unsigned long long)(pack_bytes >> 20)); } continue; }
        sent += j.file->total; }
    if (sent) { texture_epoch++; if (!said || pack_count >= said + 100) { said = pack_count; kz_log("textures: %u pictures of the pack are on the card, %llu MB", pack_count, (unsigned long long)(pack_bytes >> 20)); } }
}
Image* texture_pack(const TexDesc& d) { // right after texture_get(d): null, or the picture to show instead
    u64 hash; if (!wanted(d) || (d.fmt != 0x86 && d.fmt != 0x87 && d.fmt != 0x88 && d.fmt != 0x85) || pack->pictures.empty() || !texture_known(d, hash)) return nullptr;
    const u64 k = key_of(hash, d); auto it = pack->of_texture.find(k);
    if (it == pack->of_texture.end()) { // its name has to be worked out once
        std::vector<std::vector<u8>> top; if (!texture_levels(d, hash, 1, top)) return nullptr; // the game is writing there: next time
        std::string n = picture_name(name_hash(top[0]), d); for (char& c : n) c = (char)toupper((u8)c); auto p = pack->pictures.find(n); it = pack->of_texture.emplace(k, p == pack->pictures.end() ? nullptr : &p->second).first; }
    Picture* const p = it->second; if (!p) return nullptr;
    if (p->state == Picture::ABSENT && cur->id >= p->not_before) { p->state = Picture::READING; { std::lock_guard g(reader_lock); asked.push_back({ opening, p, p->path, d.w, d.h, nullptr }); under_way++; } reader_cv.notify_one(); }
    return p->state == Picture::SHOWN ? p->image : nullptr;
}
void texture_pack_refuse(const TexDesc& d) { // the picture that texture_pack just gave cannot be used: not for a while
    u64 hash; if (!texture_known(d, hash)) return; auto it = pack->of_texture.find(key_of(hash, d)); if (it == pack->of_texture.end() || !it->second || !it->second->image) return; picture_drop(*it->second); it->second->not_before = cur->id + 4000;
}
}
