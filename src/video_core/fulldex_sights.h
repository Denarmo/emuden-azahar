// FullDex: textures drawn with lately, by the hash of their bytes (ported from mamesj/fulldex branch 20-3ds-emulator, GPL-3.0).
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace FullDexSights {

struct WatchEntry {
    uint64_t hash;
    uint32_t width, height;
    uint64_t last; // the frame last drawn with (0: never)
    uint32_t now;  // draws with it in that frame
};

inline std::atomic<bool> active{false};
inline std::atomic<uint64_t> epoch{1};
// draws with a texture on the bottom screen (its viewport 320 rows of the sideways buffer): this frame's, the last frame's
inline std::atomic<bool> on_bottom{false};
inline std::atomic<uint32_t> bottom_now{0}, bottom_last{0};
inline std::mutex lock;
inline std::vector<WatchEntry> watched;
// (each texture hashed once a frame: its address and shape, the frame, the hash)
inline std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> hashed;

// omega-nx's fingerprint (zakuro_gpu raster.rs): four running hashes side by side, then the rest
inline uint64_t Fingerprint(const uint8_t* bytes, size_t n) {
    constexpr uint64_t K = 0x517CC1B727220A95ull;
    auto step = [](uint64_t h, uint64_t w) { return ((h << 5) | (h >> 59)) ^ w; };
    auto mul = [&](uint64_t h, uint64_t w) { return step(h, w) * K; };
    uint64_t lanes[4] = {static_cast<uint64_t>(n), 1, 2, 3};
    const size_t blocks = n / 32;
    for (size_t b = 0; b < blocks; b++) {
        for (int l = 0; l < 4; l++) {
            uint64_t w;
            std::memcpy(&w, bytes + b * 32 + l * 8, 8);
            lanes[l] = mul(lanes[l], w);
        }
    }
    uint64_t h = 0;
    for (int l = 0; l < 4; l++)
        h = mul(h, lanes[l]);
    for (size_t i = blocks * 32; i < n; i++)
        h = mul(h, bytes[i]);
    return h;
}

// bits a texel of each PICA texture format takes (RGBA8 RGB8 RGB5A1 RGB565 RGBA4 IA8 RG8 I8 A8 IA4 I4 A4 ETC1 ETC1A4)
inline uint32_t Bits(uint32_t format) {
    static const uint32_t bits[14] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8};
    return format < 14 ? bits[format] : 0;
}

inline void Watch(const uint64_t* hashes, const uint32_t* sizes, int n) {
    std::lock_guard<std::mutex> g(lock);
    watched.clear();
    hashed.clear();
    if (hashes && sizes && n > 0) {
        for (int i = 0; i < n; i++)
            watched.push_back({hashes[i], sizes[i * 2], sizes[i * 2 + 1], 0, 0});
    }
    active.store(n > 0, std::memory_order_relaxed);
    bottom_now.store(0, std::memory_order_relaxed);
    bottom_last.store(0, std::memory_order_relaxed);
}

inline uint64_t Seen(uint64_t* last, uint32_t* times, int n) {
    std::lock_guard<std::mutex> g(lock);
    for (int i = 0; i < n && i < static_cast<int>(watched.size()); i++) {
        if (last)
            last[i] = watched[i].last;
        if (times)
            times[i] = watched[i].now;
    }
    return epoch.load(std::memory_order_relaxed);
}

inline uint64_t Tick() {
    bottom_last.store(bottom_now.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
    return epoch.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline uint32_t BottomCount() {
    return bottom_last.load(std::memory_order_relaxed);
}

// a texture bound for a draw: data its bytes in memory (nullptr: not mapped)
template <class Memory>
inline void Saw(Memory& memory, uint32_t addr, uint32_t width, uint32_t height, uint32_t format) {
    if (on_bottom.load(std::memory_order_relaxed))
        bottom_now.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(lock);
    bool wanted = false;
    for (const WatchEntry& w : watched)
        if (w.width == width && w.height == height) {
            wanted = true;
            break;
        }
    if (!wanted)
        return;
    const uint64_t now = epoch.load(std::memory_order_relaxed);
    const uint64_t key = (static_cast<uint64_t>(addr) << 24) ^ (static_cast<uint64_t>(width) << 12) ^
                         height ^ (static_cast<uint64_t>(format) << 60);
    uint64_t hash;
    auto it = hashed.find(key);
    if (it != hashed.end() && it->second.first == now) {
        hash = it->second.second;
    } else {
        const size_t size = static_cast<size_t>(width) * height * Bits(format) / 8;
        const uint8_t* data = size ? memory.GetPhysicalPointer(addr) : nullptr;
        if (data == nullptr || memory.GetPhysicalPointer(addr + static_cast<uint32_t>(size) - 1) == nullptr)
            return;
        hash = Fingerprint(data, size);
        if (hashed.size() > 4096)
            hashed.clear();
        hashed[key] = {now, hash};
    }
    for (WatchEntry& w : watched)
        if (w.hash == hash) {
            if (w.last != now) {
                w.last = now;
                w.now = 0;
            }
            w.now++;
        }
}

} // namespace FullDexSights
