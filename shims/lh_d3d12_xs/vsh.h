// vsh.h - translated shaders made offline by VIctory (`victory lockhart-export`).
//
// The game ships only AMD RDNA2 machine code (its DXBC containers carry a stripped "NOBC" DXIL
// part). VIctory's translator turns each container into PC DXIL plus a description of what the
// translated program expects from the host: user data, samplers, root views. The exporter writes
// one file per container, named by the container's DXBC digest (header bytes 4..20) in hex:
//   <digest>.vsh          the plain translation
//   <digest>_masked.vsh   pixel programs translated for draws under a sample mask
// Each file is VIctory's own cache entry ("VSH1", crates/victory-gpu/src/shader_cache.rs
// encode/decode, FORMAT 1). Portable: no Windows headers (unit-tested on Linux).
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace lh::vsh {

// VSH1 stage numbers (victory-gpu shader_cache.rs STAGES).
enum Stage : uint32_t { Ls = 0, Hs = 1, Es = 2, Gs = 3, Vs = 4, Ps = 5, Ms = 6, Cs = 7 };

// Root type codes (shader_cache.rs root_code): what fills a user-data dword.
enum RootCode : uint32_t {
    Constants = 0,         // a 32-bit constant of the title's root parameter `slot`
    Descriptor = 1,        // a 64-bit buffer address (title root CBV/SRV/UAV)
    Table = 2,             // the 32-bit heap address of a descriptor table range
    ImmediateSampler = 3,  // a sampler the root signature fixes
    ResourceHeap = 4,      // the 32-bit address of the CBV/SRV/UAV heap
    SamplerHeap = 5,       // the 32-bit address of the sampler heap
    OtherBase = 6,         // 6 + x: RootType::Other(x), a dword the host computes (below)
};

// RootType::Other codes (victory-shader emit/shader.rs).
constexpr uint32_t kUserMemoryBase = 0x100;
constexpr uint32_t kUserViewAddress = 0x101;
constexpr uint32_t kUserViewBias = 0x103;
constexpr uint32_t kUserRootAddress = 0x104;
constexpr uint32_t kUserDispatchThreadsX = 0x106;
constexpr uint32_t kUserPixelMask = 0x108;

// Root views the host adds itself (in register space 1), not the title's.
constexpr uint8_t kSlotStrides = 255;
constexpr uint8_t kSlotMemory = 254;
constexpr uint8_t kSlotFaults = 253;        // a UAV
constexpr uint8_t kSlotTableStrides = 252;  // an SRV (as UAV: kSlotMeet)
constexpr uint8_t kSlotSampled = 251;       // a UAV
constexpr uint8_t kSlotViewAddresses = 250; // an SRV (as UAV: kSlotPairMisses)
constexpr uint8_t kSlotTlasBase = 230, kSlotTlasMax = 241;

// Register spaces the translated DXIL binds in.
constexpr uint32_t kUserDataSpace = 0;  // b0: user data (root constants)
constexpr uint32_t kSamplerSpace = 0;   // s<n>: immediate samplers
constexpr uint32_t kRootViewSpace = 1;  // b/t/u<title root parameter index>

struct UserData {
    uint32_t index;  // dword in the user-data buffer
    uint32_t slot;   // root parameter index in the title's root signature
    uint32_t root;   // RootCode
    uint32_t dword;  // dword within the parameter
};

struct StaticSampler {
    uint32_t filter;
    uint32_t address[3];
    float mipLodBias;
    uint32_t maxAnisotropy, comparison, border;
    float minLod, maxLod;
    // shader_cache: StaticSampler::filter_for_host / mip_lod_bias_for_host
    uint32_t host_filter(bool anisoPointMip) const {
        return (!anisoPointMip && (filter & ~0x180u) == 0x54) ? (filter | 1) : filter;
    }
    float host_bias() const {
        if (mipLodBias != mipLodBias) return 0.0f;  // NaN
        return mipLodBias < -16.0f ? -16.0f : mipLodBias > 15.99f ? 15.99f : mipLodBias;
    }
};

struct RootIndexedView {
    uint32_t tableSlot, constantSlot, constantDword, byteOffset, shift;
};

struct HostShader {
    uint32_t stage = 0;
    std::vector<uint8_t> dxil;
    std::vector<UserData> userData;
    std::vector<std::array<uint32_t, 4>> samplers;
    std::vector<StaticSampler> staticSamplers;
    std::vector<uint8_t> rootCbvs, rootSrvs, rootUavs;
    std::vector<RootIndexedView> rootIndexedViews;
    bool hasRayQueries = false;

    // Size of the user-data buffer in dwords (multiple of 4; 0 when none is read).
    uint32_t user_data_dwords() const {
        uint32_t n = 0;
        for (const UserData& u : userData) n = u.index + 1 > n ? u.index + 1 : n;
        return (n + 3) & ~3u;
    }
};

namespace detail {
struct Reader {
    const uint8_t* p;
    size_t n;
    bool take(size_t k, const uint8_t** out) {
        if (k > n) return false;
        *out = p;
        p += k;
        n -= k;
        return true;
    }
    bool word(uint32_t* v) {
        const uint8_t* q;
        if (!take(4, &q)) return false;
        memcpy(v, q, 4);
        return true;
    }
    bool count(size_t stride, uint32_t* c) { return word(c) && *c <= n / stride; }
    bool list(std::vector<uint8_t>* v) {
        uint32_t k;
        const uint8_t* q;
        if (!word(&k) || !take(k, &q)) return false;
        v->assign(q, q + k);
        return true;
    }
};
}  // namespace detail

// Mirrors shader_cache.rs decode(). False on anything malformed.
inline bool decode(const uint8_t* bytes, size_t size, HostShader* s) {
    detail::Reader r{bytes, size};
    const uint8_t* magic;
    uint32_t c;
    if (!r.take(4, &magic) || memcmp(magic, "VSH1", 4) != 0) return false;
    if (!r.word(&s->stage) || s->stage > Cs) return false;
    if (!r.list(&s->dxil)) return false;
    if (!r.count(16, &c)) return false;
    s->userData.resize(c);
    for (UserData& u : s->userData)
        if (!r.word(&u.index) || !r.word(&u.slot) || u.slot > 255 || !r.word(&u.root) || !r.word(&u.dword)) return false;
    if (!r.count(16, &c)) return false;
    s->samplers.resize(c);
    for (auto& sm : s->samplers)
        for (uint32_t& v : sm)
            if (!r.word(&v)) return false;
    if (!r.count(40, &c)) return false;
    s->staticSamplers.resize(c);
    for (StaticSampler& t : s->staticSamplers) {
        uint32_t bias, lo, hi;
        if (!r.word(&t.filter) || !r.word(&t.address[0]) || !r.word(&t.address[1]) || !r.word(&t.address[2]) ||
            !r.word(&bias) || !r.word(&t.maxAnisotropy) || !r.word(&t.comparison) || !r.word(&t.border) || !r.word(&lo) ||
            !r.word(&hi))
            return false;
        memcpy(&t.mipLodBias, &bias, 4);
        memcpy(&t.minLod, &lo, 4);
        memcpy(&t.maxLod, &hi, 4);
    }
    if (!r.list(&s->rootCbvs) || !r.list(&s->rootSrvs) || !r.list(&s->rootUavs)) return false;
    if (!r.count(20, &c)) return false;
    s->rootIndexedViews.resize(c);
    for (RootIndexedView& v : s->rootIndexedViews) {
        if (!r.word(&v.tableSlot) || !r.word(&v.constantSlot) || !r.word(&v.constantDword) || !r.word(&v.byteOffset) ||
            !r.word(&v.shift) || v.tableSlot > 255 || v.constantSlot > 255 || v.shift >= 32)
            return false;
    }
    // Ray queries (VICTORY_HW_RT=1) follow when present; Lockhart does not run them yet.
    s->hasRayQueries = r.n > 0;
    return true;
}

// "<32 hex digits>[_masked].vsh" for a container (DXBC digest = header bytes 4..20).
inline std::string file_name(const uint8_t* container, bool masked) {
    static const char hex[] = "0123456789abcdef";
    std::string s;
    for (int i = 4; i < 20; i++) {
        s += hex[container[i] >> 4];
        s += hex[container[i] & 15];
    }
    s += masked ? "_masked.vsh" : ".vsh";
    return s;
}

}  // namespace lh::vsh
