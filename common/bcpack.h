// bcpack.h - BCPack decoding: lossless packing of BC1-BC7 block streams, as the console's
// DirectStorage hardware unpacks them (DirectStorage request option bits 1-4 = BC format).
//
// A C++ port of VIctory's crates/victory-formats/src/bcpack.rs (GPL-3.0-or-later, like this
// project). Its provenance (docs/bcpack.md and docs/bcpack-third-party.md in VIctory): the lane
// scheduler and BC2 reconstruction adapted from Mandy #2567 (GPL-3.0-or-later); BC2 constants
// from Xbox2Windows (MIT); the per-lane scheduling from Microsoft's silicon-rans (MIT).
//
// A packed stream has no header. It is 12, 15 or 16 interleaved rANS lanes; each lane is a run of
// fragments (header byte, length, payload) coded with one of 128 static models, and a fixed
// schedule decides which lane takes the next input byte. The lanes' symbols form one record per
// block: two back references (to one of the last 256 blocks, or to a per-format dictionary that
// stands in for blocks -1 to -255) and the residuals of the endpoints and indices against them.
//
// Portable (no Windows headers): tools/bcpack_test.cpp runs VIctory's 1,076 golden cases.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace lh::bcpack {

namespace detail {
#include "bcpack_tables.inc"
#include "bcpack_bc2.inc"

constexpr size_t kModels = 128, kBuckets = 9, kHistory = 256, kDictionary = 255, kStrip = 256, kRoundBytes = 8;
constexpr uint32_t kLow = 1u << 24;
constexpr int16_t kNone = -1;
constexpr size_t kTablesSize = kModels * kBuckets * 2 + 256 + 64 + 256 + 64 + 64 + 512 * 2 +
                               kDictionary * (6 + 16 + 8 + 32 + 2 + 16 + 4 + 32 + 25 + 33 + 50 + 66);
static_assert(sizeof(kBcpackTables) == kTablesSize, "BCPack table size");

struct Spread {
    uint8_t s4[16];
    uint16_t s8[256];
    int8_t nib[256][2];  // [even, odd] bit-deinterleaved 4-bit zigzag residuals
    Spread() {
        for (int v = 0; v < 16; v++) {
            uint8_t o = 0;
            for (int k = 0; k < 4; k++) o |= (uint8_t)(((v >> k) & 1) << (2 * k));
            s4[v] = o;
        }
        for (int v = 0; v < 256; v++) s8[v] = (uint16_t)(s4[v & 15] | (s4[v >> 4] << 8));
        for (int b = 0; b < 256; b++) {
            uint8_t even = 0, odd = 0;
            for (int k = 0; k < 4; k++) {
                even |= (uint8_t)(((b >> (2 * k)) & 1) << k);
                odd |= (uint8_t)(((b >> (2 * k + 1)) & 1) << k);
            }
            nib[b][0] = (int8_t)((int8_t)(even >> 1) ^ (int8_t)-(int8_t)(even & 1));
            nib[b][1] = (int8_t)((int8_t)(odd >> 1) ^ (int8_t)-(int8_t)(odd & 1));
        }
    }
};
inline const Spread& spread() {
    static const Spread s;
    return s;
}

constexpr uint64_t M3_LO2 = 03333333333333333ull, M3_HI1 = 04444444444444444ull, M3_LSB = 01111111111111111ull;

struct BucketEntry {
    uint64_t recip = 0;
    uint16_t eff_start = 0, eff_freq = 0, last_slot = 0;
    uint8_t base_sym = 0;
};
struct ModelTable {
    BucketEntry buckets[16];
    uint8_t window[256] = {};
};
struct Ctrl7Meta {
    uint16_t ctrl = 0, header_bits = 0, anchor_mask = 0;
    uint8_t header_len = 0, mode = 0, subsets = 0, columns = 0;
    bool has_pbits = false;
    uint8_t idx_bits[2] = {}, prec[4] = {}, order[4] = {};
};
struct Bc1Entry { uint8_t ep[6] = {}; uint32_t ix = 0; };
struct Bc3Entry { uint8_t ep[8] = {}; uint64_t ix_a = 0; uint32_t ix_c = 0; };
struct Bc4Entry { uint8_t ep[2] = {}; uint64_t ix = 0; };
struct Bc5Entry { uint8_t ep[4] = {}; uint64_t ix0 = 0, ix1 = 0; };
struct Bc6Ep { uint16_t e[4][3] = {}; };
struct Bc6Ix { uint8_t mode = 0; int16_t ix[16] = {}; };
struct Bc7Ep { uint16_t ctrl = 0; uint16_t rows[3][8] = {}; };
struct Bc7Ix { uint8_t bits[2] = {}; int16_t ix[2][16] = {}; };
struct Bc6Pair { Bc6Ep ep; Bc6Ix ix; };
struct Bc7Pair { Bc7Ep ep; Bc7Ix ix; };

// Public BC7 anchor indices: second subset of two; second and third of three.
constexpr uint8_t ANCHOR2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8,
                                 2, 2, 8, 8, 2, 2, 15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2,
                                 2, 15, 15, 15, 15, 15, 2, 2, 15};
constexpr uint8_t ANCHOR3A[64] = {3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5,
                                  15, 15, 8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15, 3, 15, 5, 5, 5, 8, 5, 10, 5,
                                  10, 8, 13, 15, 12, 3, 3};
constexpr uint8_t ANCHOR3B[64] = {15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15, 8, 15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6,
                                  10, 15, 15, 10, 8, 15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6, 6, 8, 15, 3, 15, 15, 15,
                                  15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8};
constexpr uint8_t BC7_BITS[8][4] = {{4, 4, 4, 0}, {6, 6, 6, 0}, {5, 5, 5, 0}, {7, 7, 7, 0},
                                    {5, 5, 5, 6}, {7, 7, 7, 8}, {7, 7, 7, 7}, {5, 5, 5, 5}};
constexpr uint8_t BC7_INDEX[8][2] = {{3, 0}, {3, 0}, {2, 0}, {2, 0}, {3, 2}, {2, 2}, {4, 0}, {2, 0}};
inline bool pbits(unsigned mode) { return mode == 0 || mode == 1 || mode == 3 || mode == 6 || mode == 7; }
inline unsigned rotation(uint16_t ctrl) { return ((ctrl & 7) == 4 || (ctrl & 7) == 5) ? ((ctrl >> 3) & 3) : 0; }
inline void bc7_precision(uint16_t ctrl, uint8_t p[4]) {
    const unsigned mode = ctrl & 7, rot = rotation(ctrl);
    memcpy(p, BC7_BITS[mode], 4);
    if (rot != 0) { uint8_t t = p[3]; p[3] = p[rot - 1]; p[rot - 1] = t; }
    else if (pbits(mode)) p[0] += 1;
}
inline Ctrl7Meta build_ctrl7_meta(uint16_t ctrl) {
    Ctrl7Meta m;
    if (ctrl == 0) return m;
    const unsigned mode = ctrl & 7, subsets = (ctrl & 0xff) >> 6, part = (ctrl >> 8) & 63, rot = rotation(ctrl);
    uint8_t prec[4];
    bc7_precision(ctrl, prec);
    uint8_t order[4] = {0, 1, 2, 3};
    if (rot != 0) { uint8_t t = order[3]; order[3] = order[rot - 1]; order[rot - 1] = t; }
    uint16_t anchor = subsets == 2 ? (uint16_t)(1u | (1u << ANCHOR2[part]))
                    : subsets == 3 ? (uint16_t)(1u | (1u << ANCHOR3A[part]) | (1u << ANCHOR3B[part])) : (uint16_t)1;
    uint16_t hb = (uint16_t)(1u << mode);
    uint8_t hl = (uint8_t)(mode + 1);
    switch (mode) {
        case 0: hb |= (uint16_t)((part & 0xf) << hl); hl += 4; break;
        case 1: case 2: case 3: case 7: hb |= (uint16_t)((part & 0x3f) << hl); hl += 6; break;
        case 4: hb |= (uint16_t)((rot & 3) << hl); hl += 2; hb |= (uint16_t)(((ctrl >> 5) & 1) << hl); hl += 1; break;
        case 5: hb |= (uint16_t)((rot & 3) << hl); hl += 2; break;
        default: break;
    }
    m.ctrl = ctrl;
    m.header_bits = hb;
    m.anchor_mask = anchor;
    m.header_len = hl;
    m.mode = (uint8_t)mode;
    m.subsets = (uint8_t)subsets;
    m.columns = prec[3] > 0 ? 8 : 6;
    m.has_pbits = pbits(mode);
    m.idx_bits[0] = BC7_INDEX[mode][0];
    m.idx_bits[1] = BC7_INDEX[mode][1];
    memcpy(m.prec, prec, 4);
    memcpy(m.order, order, 4);
    return m;
}
inline uint32_t pack_ix2(const uint8_t* ix) {
    uint32_t o = 0;
    for (int p = 0; p < 16; p++) o |= (uint32_t)(ix[p] & 3) << (2 * p);
    return o;
}
inline uint64_t pack_ix3(const uint8_t* ix) {
    uint64_t o = 0;
    for (int p = 0; p < 16; p++) o |= (uint64_t)(ix[p] & 7) << (3 * p);
    return o;
}
}  // namespace detail

// The format's constant tables, parsed once.
struct Tables {
    detail::ModelTable models[detail::kModels];
    uint16_t rank1_quad[256], rank3c_quad[256];
    uint8_t rank3a_pair[64], rank4_pair[64], rank5_pair[64];
    detail::Ctrl7Meta ctrl7_meta[512];
    detail::Bc1Entry bc1[detail::kDictionary];
    detail::Bc3Entry bc3[detail::kDictionary];
    detail::Bc4Entry bc4[detail::kDictionary];
    detail::Bc5Entry bc5[detail::kDictionary];
    detail::Bc6Pair bc6[detail::kDictionary];
    detail::Bc7Pair bc7[detail::kDictionary];
    const char* error = nullptr;

    // Reads the table file: 128 x 9 u16 model frequencies, the rank tables (BC1 256, BC3 alpha 64
    // and colour 256, BC4 64, BC5 64), 512 u16 BC7 control words, then 255 dictionary entries per
    // format. Little-endian, no padding. Every model must tile 65536.
    void parse(const uint8_t* b, size_t len) {
        using namespace detail;
        if (len != kTablesSize) { error = "table file has the wrong size"; return; }
        size_t at = 0;
        auto u8 = [&]() { return b[at++]; };
        auto u16 = [&]() { uint16_t v = (uint16_t)(b[at] | (b[at + 1] << 8)); at += 2; return v; };
        for (size_t m = 0; m < kModels; m++) {
            uint32_t f[kBuckets];
            for (size_t i = 0; i < kBuckets; i++) f[i] = u16();
            const size_t used = m / 16 + 2;
            uint32_t st[kBuckets + 1] = {};
            uint64_t rec[kBuckets] = {};
            uint32_t pos = 0;
            for (size_t bk = 0; bk < used; bk++) {
                if (f[bk] == 0) { error = "a model has an empty bucket"; return; }
                st[bk] = pos;
                rec[bk] = ((1ull << 32) + f[bk] - 1) / f[bk];
                pos += f[bk] << (bk ? bk - 1 : 0);
            }
            if (pos != (1u << 16)) { error = "a model does not tile 65536"; return; }
            for (size_t bk = used; bk <= kBuckets; bk++) st[bk] = 1u << 16;
            ModelTable& mt = models[m];
            mt = ModelTable{};
            mt.buckets[0].recip = 0;
            mt.buckets[0].eff_start = 1;
            mt.buckets[0].eff_freq = (uint16_t)(f[0] - 1);
            mt.buckets[0].last_slot = (uint16_t)(st[1] - 1);
            mt.buckets[0].base_sym = 0;
            for (size_t bk = 1; bk < used; bk++) {
                mt.buckets[bk].recip = rec[bk];
                mt.buckets[bk].eff_start = (uint16_t)st[bk];
                mt.buckets[bk].eff_freq = (uint16_t)f[bk];
                mt.buckets[bk].last_slot = (uint16_t)(st[bk + 1] - 1);
                mt.buckets[bk].base_sym = (uint8_t)(1u << (bk - 1));
            }
            for (size_t bk = used; bk < 16; bk++) mt.buckets[bk].last_slot = 0xFFFF;
            for (uint32_t w = 0; w < 256; w++) {
                const uint32_t first = w << 8;
                uint8_t c = 0;
                for (size_t k = 1; k <= kBuckets; k++)
                    if (st[k] <= first) c++;
                mt.window[w] = c;
            }
        }
        auto quad = [&](uint16_t* out) {
            for (int i = 0; i < 256; i++) { uint8_t v = u8(); out[i] = (uint16_t)((v & 0x0f) | ((v & 0xf0) << 4)); }
        };
        auto pair = [&](uint8_t* out) {
            for (int i = 0; i < 64; i++) { uint8_t v = u8(); out[i] = (uint8_t)((v & 7) | (((v >> 4) & 7) << 3)); }
        };
        quad(rank1_quad);
        pair(rank3a_pair);
        quad(rank3c_quad);
        pair(rank4_pair);
        pair(rank5_pair);
        for (int i = 0; i < 512; i++) ctrl7_meta[i] = build_ctrl7_meta(u16());
        for (size_t i = 0; i < kDictionary; i++) {
            for (int k = 0; k < 6; k++) bc1[i].ep[k] = u8();
            bc1[i].ix = pack_ix2(b + at);
            at += 16;
        }
        for (size_t i = 0; i < kDictionary; i++) {
            for (int k = 0; k < 8; k++) bc3[i].ep[k] = u8();
            bc3[i].ix_a = pack_ix3(b + at);
            bc3[i].ix_c = pack_ix2(b + at + 16);
            at += 32;
        }
        for (size_t i = 0; i < kDictionary; i++) {
            for (int k = 0; k < 2; k++) bc4[i].ep[k] = u8();
            bc4[i].ix = pack_ix3(b + at);
            at += 16;
        }
        for (size_t i = 0; i < kDictionary; i++) {
            for (int k = 0; k < 4; k++) bc5[i].ep[k] = u8();
            bc5[i].ix0 = pack_ix3(b + at);
            bc5[i].ix1 = pack_ix3(b + at + 16);
            at += 32;
        }
        for (size_t i = 0; i < kDictionary; i++) {
            u8();  // the endpoint entry's mode byte plays no part in decoding
            for (int e = 0; e < 4; e++)
                for (int c = 0; c < 3; c++) bc6[i].ep.e[e][c] = u16();
            bc6[i].ix.mode = u8();
            for (int p = 0; p < 16; p++) bc6[i].ix.ix[p] = (int16_t)u16();
        }
        for (size_t i = 0; i < kDictionary; i++) {
            bc7[i].ep.ctrl = u16();
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 8; c++) bc7[i].ep.rows[r][c] = u16();
            bc7[i].ix.bits[0] = u8();
            bc7[i].ix.bits[1] = u8();
            // Microsoft's decoder takes the word after the widths as pixel 0's index, so the stored
            // indices land one pixel late and the last spills into set 1 (no entry uses it).
            for (int s = 0; s < 2; s++)
                for (int p = 0; p < 16; p++) bc7[i].ix.ix[s][p] = (int16_t)u16();
        }
    }
    static const Tables& builtin() {
        static const std::unique_ptr<Tables> t = [] {
            std::unique_ptr<Tables> p(new Tables());
            p->parse(detail::kBcpackTables, sizeof(detail::kBcpackTables));
            return p;
        }();
        return *t;
    }
};

namespace detail {

constexpr uint8_t BC1_WIDTHS[12] = {7, 7, 4, 5, 4, 4, 5, 4, 7, 7, 7, 7};
constexpr uint8_t BC2_WIDTHS[15] = {3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 4, 5, 4, 7, 7};
constexpr uint8_t BC3_WIDTHS[12] = {3, 3, 7, 5, 5, 5, 5, 4, 5, 4, 7, 7};
constexpr uint8_t BC4_WIDTHS[12] = {7, 7, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5};
constexpr uint8_t BC5_WIDTHS[12] = {3, 3, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5};
constexpr uint8_t BC6_WIDTHS[16] = {3, 3, 7, 7, 7, 4, 4, 4, 5, 5, 5, 7, 7, 7, 7, 4};
constexpr uint8_t BC7_WIDTHS[16] = {3, 3, 7, 7, 7, 7, 7, 6, 6, 4, 5, 7, 7, 7, 7, 4};

// One lane tracks its output budget independently; finished lanes stop asking for bytes.
struct Lane {
    uint8_t phase = 0;  // 0/1/2 header, 3 payload, 4 drain, 5 finished
    uint8_t model = 0;
    uint32_t x = 0, left = 0;
    size_t remaining = 0;
    bool reset = false, longf = false;
    uint8_t zeros = 0;
    int16_t latch = kNone, out = kNone;

    static void decode_symbol(const ModelTable& model, uint32_t x, uint8_t& sym, uint32_t& next) {
        const uint16_t slot16 = (uint16_t)x;
        size_t b = model.window[slot16 >> 8] & 15;
        while (model.buckets[b].last_slot < slot16) b = (b + 1) & 15;
        const BucketEntry& e = model.buckets[b];
        const uint32_t offset = (uint32_t)slot16 - (uint32_t)e.eff_start;
        const uint32_t q = (uint32_t)(((uint64_t)offset * e.recip) >> 32);
        sym = (uint8_t)((uint32_t)e.base_sym + q);
        const uint32_t f = e.eff_freq;
        next = ((x >> 16) - q) * f + offset;
    }

    const char* step_slow(uint8_t width, const Tables& t) {
        if (phase < 3) {
            if (latch < 0) return nullptr;
            const uint8_t b = (uint8_t)latch;
            latch = kNone;
            switch (phase) {
                case 0: {
                    const uint8_t hi = b >> 6;
                    if (hi > width || (uint8_t)(width - hi) >= 8) return "invalid lane alphabet";
                    model = (uint8_t)((width - hi) * 16 + (b & 15));
                    reset = (b & 0x10) != 0;
                    longf = (b & 0x20) != 0;
                    zeros = 0;
                    left = 0;
                    phase = 1;
                    break;
                }
                case 1:
                    if (longf) { left = b; phase = 2; }
                    else { left = (uint32_t)b + 1; phase = 3; }
                    break;
                default:
                    left = (((uint32_t)b << 8) | left) + 257;
                    phase = 3;
                    break;
            }
            return nullptr;
        }
        if (phase == 5) return nullptr;
        if (phase == 3 && x < kLow && left > 0 && latch >= 0) {
            x = (x << 8) | (uint32_t)latch;
            latch = kNone;
            left -= 1;
        }
        // A flushed fragment can omit up to two terminal zero bytes.
        if (reset && left == 0) {
            while (x != 0 && x < kLow && zeros < 2) { x <<= 8; zeros++; }
        }
        const uint32_t before = x;
        if (before > kLow && remaining > 0) {
            if ((uint16_t)before == 0) return "unused rANS slot";
            uint8_t sym;
            uint32_t next;
            decode_symbol(t.models[model], before, sym, next);
            x = next;
            out = sym;
            remaining -= 1;
        }
        if (phase == 3 && left == 0) {
            if (remaining == 0) phase = 5;
            else if (before == kLow) { phase = 0; zeros = 0; if (reset) x = 0; }
            else phase = 4;
        } else if (phase == 4 && before <= kLow) {
            if (remaining == 0) phase = 5;
            else {
                if (reset && before != kLow) return "invalid flushed fragment";
                phase = 0;
                zeros = 0;
                if (reset) x = 0;
            }
        }
        return nullptr;
    }
};

// Advances the eight-byte schedule in two phases: grant input and publish pending symbols, then
// step the lanes. A full output slot stalls that lane. One 256-block strip of records is staged.
template <size_t LANES, size_t PER, size_t STRIDE>
const char* lanes_strip(const Tables& t, const uint8_t (&widths)[LANES], Lane (&lanes)[LANES], const uint8_t* src,
                        size_t srcLen, size_t& src_pos, uint8_t (*records)[STRIDE], size_t nrec) {
    static_assert(STRIDE == LANES * PER, "stride");
    if (nrec == 0) return nullptr;
    const size_t symbols = nrec * PER;
    size_t pos = 0;
    const bool final_strip = nrec * PER == lanes[0].remaining + (lanes[0].out >= 0 ? 1 : 0);
    uint32_t slots = 0;
    int idle = 0;
    const uint32_t all = (uint32_t)((1ull << LANES) - 1);
    for (;;) {
        // Inside payloads, headers and flush transitions cannot occur for min(left, remaining) - 1
        // rounds: fuse the two phases per lane there.
        size_t rounds = SIZE_MAX;
        for (size_t j = 0; j < LANES; j++) {
            const Lane& lane = lanes[j];
            if (lane.phase != 3) { rounds = 0; break; }
            if (lane.left < rounds) rounds = lane.left;
            if (lane.remaining < rounds) rounds = lane.remaining;
        }
        if (rounds > (size_t)UINT32_MAX) rounds = UINT32_MAX;
        rounds = rounds ? rounds - 1 : 0;
        while (rounds > 0 && srcLen - src_pos >= kRoundBytes) {
            size_t taken = 0;
            bool progress = false;
            for (size_t j = 0; j < LANES; j++) {
                Lane& lane = lanes[j];
                const uint32_t bit = 1u << j;
                const bool need = lane.latch < 0;
                if ((lane.out >= 0 && (slots & bit) != 0) || (need && taken == kRoundBytes)) continue;
                if (need) {
                    lane.latch = src[src_pos + taken];
                    taken++;
                    progress = true;
                }
                if (lane.out >= 0) {
                    records[pos / PER][j * PER + pos % PER] = (uint8_t)lane.out;
                    lane.out = kNone;
                    slots |= bit;
                    progress = true;
                }
                uint32_t x = lane.x;
                if (x < kLow && lane.latch >= 0) {
                    x = (x << 8) | (uint32_t)lane.latch;
                    lane.latch = kNone;
                    lane.left -= 1;
                }
                if (x > kLow) {
                    if ((uint16_t)x == 0) return "unused rANS slot";
                    uint8_t sym;
                    uint32_t next;
                    Lane::decode_symbol(t.models[lane.model], x, sym, next);
                    lane.x = next;
                    lane.out = sym;
                    lane.remaining -= 1;
                } else {
                    lane.x = x;
                }
            }
            src_pos += taken;
            if (slots == all) {
                slots = 0;
                pos++;
                if (!final_strip && pos == symbols) return nullptr;
            }
            idle = progress ? 0 : idle + 1;
            if (idle > 64) return "the stream ends early or is corrupt";
            rounds--;
        }
        size_t taken = 0;
        uint32_t stalled = 0;
        bool progress = false;
        for (size_t j = 0; j < LANES; j++) {
            Lane& lane = lanes[j];
            const uint32_t bit = 1u << j;
            const bool blocked = lane.out >= 0 && (slots & bit) != 0;
            const bool need = lane.latch < 0 && (lane.phase < 3 || (lane.phase == 3 && lane.left > 0));
            if (blocked || (need && (taken == kRoundBytes || src_pos == srcLen))) {
                stalled |= bit;
                continue;
            }
            if (need) {
                lane.latch = src[src_pos];
                src_pos++;
                taken++;
                progress = true;
            }
            if (lane.out >= 0) {
                if (pos >= symbols) return "too many lane symbols";
                records[pos / PER][j * PER + pos % PER] = (uint8_t)lane.out;
                lane.out = kNone;
                slots |= bit;
                progress = true;
            }
        }
        bool finished = true;
        for (size_t j = 0; j < LANES; j++) {
            Lane& lane = lanes[j];
            if ((stalled & (1u << j)) == 0) {
                const uint8_t phase = lane.phase;
                if (const char* e = lane.step_slow(widths[j], t)) return e;
                if (phase != lane.phase) progress = true;
            }
            finished = finished && lane.phase == 5 && lane.out < 0;
        }
        if (slots == all) {
            slots = 0;
            pos++;
        }
        if (!final_strip && pos == symbols) return nullptr;
        if (finished) {
            if (pos != symbols) return "invalid lane terminal state";
            for (size_t j = 0; j < LANES; j++) {
                const uint32_t x = lanes[j].x;
                if (!(x == kLow || x == 0x10000 || x == 0x100) || lanes[j].remaining != 0) return "invalid lane terminal state";
            }
            for (size_t k = src_pos; k < srcLen; k++)
                if (src[k] != 0) return "nonzero data after the stream";
            return nullptr;
        }
        idle = progress ? 0 : idle + 1;
        if (idle > 64) return "the stream ends early or is corrupt";
    }
}

inline uint8_t interleave(uint8_t a, uint8_t b) { return (uint8_t)(spread().s4[a & 15] | (spread().s4[b & 15] << 1)); }
inline uint16_t wide(uint8_t a, uint8_t b) { return (uint16_t)(spread().s8[a] | (spread().s8[b] << 1)); }
inline uint8_t zz_u8(uint8_t v) { return (uint8_t)((v >> 1) ^ (uint8_t)(0u - (v & 1u))); }
inline uint16_t zz_u16(uint8_t v) { return (uint16_t)((uint16_t)(v >> 1) ^ (uint16_t)(0u - (uint16_t)(v & 1u))); }
inline void references_unpaired(const uint8_t* s, size_t& ep, size_t& ix) {
    const uint8_t d = s[0], i = s[1];
    const uint8_t delta = zz_u8(d);
    ep = (uint8_t)(i + delta);
    ix = i;
}
inline void references_paired(const uint8_t* s, size_t& ep, size_t& ix) {
    const uint8_t d = interleave(s[0], s[1]), i = interleave(s[2], s[3]);
    const uint8_t delta = zz_u8(d);
    ep = (uint8_t)(i + delta);
    ix = i;
}
// Block i's reference r: 0 none, else r blocks back, before the first block into the dictionary.
template <class T>
inline const T& pick(size_t i, size_t r, const T* history, const T* dictionary, const T& zero) {
    if (r == 0) return zero;
    if (r <= i) return history[(i - r) & (kHistory - 1)];
    return dictionary[r - i - 1];
}
inline uint32_t swar_add2(uint32_t a, uint32_t b) {
    return ((a & 0x55555555u) + (b & 0x55555555u)) ^ ((a ^ b) & 0xaaaaaaaau);
}
inline uint32_t swar_bc1_code(uint32_t ix) { return ((ix >> 1) & 0x55555555u) | ((ix ^ (ix << 1)) & 0xaaaaaaaau); }
inline uint64_t swar_add3(uint64_t a, uint64_t b) { return ((a & M3_LO2) + (b & M3_LO2)) ^ ((a ^ b) & M3_HI1); }
inline uint64_t swar_bc4_code(uint64_t ix) {
    const uint64_t nz = (ix | (ix >> 1) | (ix >> 2)) & M3_LSB;
    const uint64_t s7 = (ix & (ix >> 1) & (ix >> 2)) & M3_LSB;
    return swar_add3(ix, nz + s7);
}
inline uint32_t quads_packed(const uint16_t* rq, uint8_t s0, uint8_t s1, uint8_t s2, uint8_t s3) {
    return (uint32_t)rq[s0] | ((uint32_t)rq[s1] << 4) | ((uint32_t)rq[s2] << 16) | ((uint32_t)rq[s3] << 20);
}
inline uint64_t pairs_packed(const uint8_t* rp, const uint8_t* s) {
    uint64_t v = 0;
    for (int k = 0; k < 8; k++) v |= (uint64_t)rp[s[k] & 63] << (6 * k);
    return v;
}
inline void put_le64(uint8_t* out, uint64_t v) {
    for (int k = 0; k < 8; k++) out[k] = (uint8_t)(v >> (8 * k));
}
inline void write_bc1_color(const uint8_t* ep, uint32_t ix, uint8_t* out) {
    const uint16_t c0 = (uint16_t)((ep[0] << 11) | (ep[1] << 5) | ep[2]);
    const uint16_t c1 = (uint16_t)((ep[3] << 11) | (ep[4] << 5) | ep[5]);
    put_le64(out, (uint64_t)c0 | ((uint64_t)c1 << 16) | ((uint64_t)swar_bc1_code(ix) << 32));
}
inline void write_bc4_alpha(uint8_t e0, uint8_t e1, uint64_t ix, uint8_t* out) {
    put_le64(out, (uint64_t)(uint8_t)(e0 ^ 0x80) | ((uint64_t)(uint8_t)(e1 ^ 0x80) << 8) | (swar_bc4_code(ix) << 16));
}

// Records of one strip; static per thread to keep large arrays off the stack.
template <size_t STRIDE>
inline uint8_t (*strip_buffer())[STRIDE] {
    thread_local std::unique_ptr<uint8_t[][STRIDE]> buf(new uint8_t[kStrip][STRIDE]);
    return buf.get();
}

inline const char* decode_bc1(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, const Tables& t) {
    Lane lanes[12];
    for (Lane& l : lanes) l.remaining = dstLen / 8;
    size_t src_pos = 0, block_base = 0;
    auto recs = strip_buffer<12>();
    std::unique_ptr<Bc1Entry[]> history(new Bc1Entry[kHistory]);
    const Bc1Entry zero{};
    for (size_t off = 0; off < dstLen; off += kStrip * 8) {
        const size_t n = (dstLen - off < kStrip * 8 ? dstLen - off : kStrip * 8) / 8;
        if (const char* e = lanes_strip<12, 1, 12>(t, BC1_WIDTHS, lanes, src, srcLen, src_pos, recs, n)) return e;
        for (size_t k = 0; k < n; k++) {
            const uint8_t* s = recs[k];
            const size_t i = block_base + k;
            size_t epr, ixr;
            references_unpaired(s, epr, ixr);
            const uint8_t* er = pick(i, epr, history.get(), t.bc1, zero).ep;
            const uint32_t ir = pick(i, ixr, history.get(), t.bc1, zero).ix;
            Bc1Entry e;
            e.ep[0] = (uint8_t)((er[0] + zz_u8(s[2])) & 0x1f);
            e.ep[1] = (uint8_t)((er[1] + zz_u8(s[3])) & 0x3f);
            e.ep[2] = (uint8_t)((er[2] + zz_u8(s[4])) & 0x1f);
            e.ep[3] = (uint8_t)((er[3] + zz_u8(s[5])) & 0x1f);
            e.ep[4] = (uint8_t)((er[4] + zz_u8(s[6])) & 0x3f);
            e.ep[5] = (uint8_t)((er[5] + zz_u8(s[7])) & 0x1f);
            e.ix = swar_add2(ir, quads_packed(t.rank1_quad, s[8], s[9], s[10], s[11]));
            history[i & (kHistory - 1)] = e;
            write_bc1_color(e.ep, e.ix, dst + off + k * 8);
        }
        block_base += n;
    }
    return nullptr;
}

// BC2: explicit 4-bit alpha predicted with the endpoints, independent colour-index reference;
// fifteen lanes.
inline const char* decode_bc2(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, const Tables& t) {
    Lane lanes[15];
    for (Lane& l : lanes) l.remaining = dstLen / 16 * 2;
    size_t src_pos = 0, block_base = 0;
    auto recs = strip_buffer<30>();
    const Bc2Entry zero{};
    std::unique_ptr<Bc2Entry[]> history(new Bc2Entry[kHistory]());
    for (size_t off = 0; off < dstLen; off += kStrip * 16) {
        const size_t n = (dstLen - off < kStrip * 16 ? dstLen - off : kStrip * 16) / 16;
        if (const char* e = lanes_strip<15, 2, 30>(t, BC2_WIDTHS, lanes, src, srcLen, src_pos, recs, n)) return e;
        for (size_t k = 0; k < n; k++) {
            const uint8_t* s = recs[k];
            uint8_t* out = dst + off + k * 16;
            const size_t i = block_base + k;
            size_t er, xr;
            references_paired(s, er, xr);
            const Bc2Entry ep = pick(i, er, history.get(), kBc2Dictionary, zero);
            const Bc2Entry ix = pick(i, xr, history.get(), kBc2Dictionary, zero);
            Bc2Entry st = zero;
            uint64_t alpha = 0;
            for (int p = 0; p < 16; p++) {
                st.alpha[p] = (uint8_t)((ep.alpha[p] + zz_u8(s[4 + p])) & 15);
                alpha |= (uint64_t)(st.alpha[p] ^ 8) << (4 * p);
            }
            for (int c = 0; c < 3; c++) {
                const int bits = c == 1 ? 6 : 5;
                for (int e = 0; e < 2; e++) {
                    const int p = 3 * e + c;
                    st.ep[p] = (uint8_t)((ep.ep[p] + zz_u8(s[20 + 2 * c + e])) & ((1 << bits) - 1));
                }
            }
            static const int offs[4] = {0, 1, 4, 5};
            for (int q = 0; q < 4; q++) {
                const int base = (q >> 1) * 8 + (q & 1) * 2;
                for (int kk = 0; kk < 4; kk++) {
                    const int p = base + offs[kk];
                    st.ix[p] = (uint8_t)((ix.ix[p] + kBc2Rank[s[26 + q]][kk]) & 3);
                }
            }
            put_le64(out, alpha);
            write_bc1_color(st.ep, pack_ix2(st.ix), out + 8);
            history[i & (kHistory - 1)] = st;
        }
        block_base += n;
    }
    return nullptr;
}

inline const char* decode_bc3(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, const Tables& t) {
    Lane lanes[12];
    for (Lane& l : lanes) l.remaining = dstLen / 16 * 2;
    size_t src_pos = 0, block_base = 0;
    auto recs = strip_buffer<24>();
    std::unique_ptr<Bc3Entry[]> history(new Bc3Entry[kHistory]);
    const Bc3Entry zero{};
    for (size_t off = 0; off < dstLen; off += kStrip * 16) {
        const size_t n = (dstLen - off < kStrip * 16 ? dstLen - off : kStrip * 16) / 16;
        if (const char* e = lanes_strip<12, 2, 24>(t, BC3_WIDTHS, lanes, src, srcLen, src_pos, recs, n)) return e;
        for (size_t k = 0; k < n; k++) {
            const uint8_t* s = recs[k];
            uint8_t* out = dst + off + k * 16;
            const size_t i = block_base + k;
            size_t epr, ixr;
            references_paired(s, epr, ixr);
            const uint8_t* er = pick(i, epr, history.get(), t.bc3, zero).ep;
            const Bc3Entry& ir = pick(i, ixr, history.get(), t.bc3, zero);
            Bc3Entry e;
            e.ep[0] = (uint8_t)((er[0] + zz_u8(s[14])) & 0x1f);
            e.ep[1] = (uint8_t)((er[1] + zz_u8(s[16])) & 0x3f);
            e.ep[2] = (uint8_t)((er[2] + zz_u8(s[18])) & 0x1f);
            e.ep[3] = (uint8_t)((er[3] + zz_u8(s[15])) & 0x1f);
            e.ep[4] = (uint8_t)((er[4] + zz_u8(s[17])) & 0x3f);
            e.ep[5] = (uint8_t)((er[5] + zz_u8(s[19])) & 0x1f);
            e.ep[6] = (uint8_t)(er[6] + zz_u8(s[4]));
            e.ep[7] = (uint8_t)(er[7] + zz_u8(s[5]));
            e.ix_a = swar_add3(ir.ix_a, pairs_packed(t.rank3a_pair, s + 6));
            e.ix_c = swar_add2(ir.ix_c, quads_packed(t.rank3c_quad, s[20], s[21], s[22], s[23]));
            history[i & (kHistory - 1)] = e;
            write_bc4_alpha(e.ep[6], e.ep[7], e.ix_a, out);
            write_bc1_color(e.ep, e.ix_c, out + 8);
        }
        block_base += n;
    }
    return nullptr;
}

inline const char* decode_bc4(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, const Tables& t) {
    Lane lanes[12];
    for (Lane& l : lanes) l.remaining = dstLen / 8;
    size_t src_pos = 0, block_base = 0;
    auto recs = strip_buffer<12>();
    std::unique_ptr<Bc4Entry[]> history(new Bc4Entry[kHistory]);
    const Bc4Entry zero{};
    for (size_t off = 0; off < dstLen; off += kStrip * 8) {
        const size_t n = (dstLen - off < kStrip * 8 ? dstLen - off : kStrip * 8) / 8;
        if (const char* e = lanes_strip<12, 1, 12>(t, BC4_WIDTHS, lanes, src, srcLen, src_pos, recs, n)) return e;
        for (size_t k = 0; k < n; k++) {
            const uint8_t* s = recs[k];
            const size_t i = block_base + k;
            size_t epr, ixr;
            references_unpaired(s, epr, ixr);
            const uint8_t* er = pick(i, epr, history.get(), t.bc4, zero).ep;
            const uint64_t ir = pick(i, ixr, history.get(), t.bc4, zero).ix;
            Bc4Entry e;
            e.ep[0] = (uint8_t)(er[0] + zz_u8(s[2]));
            e.ep[1] = (uint8_t)(er[1] + zz_u8(s[3]));
            e.ix = swar_add3(ir, pairs_packed(t.rank4_pair, s + 4));
            history[i & (kHistory - 1)] = e;
            write_bc4_alpha(e.ep[0], e.ep[1], e.ix, dst + off + k * 8);
        }
        block_base += n;
    }
    return nullptr;
}

inline const char* decode_bc5(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, const Tables& t) {
    Lane lanes[12];
    for (Lane& l : lanes) l.remaining = dstLen / 16 * 2;
    size_t src_pos = 0, block_base = 0;
    auto recs = strip_buffer<24>();
    std::unique_ptr<Bc5Entry[]> history(new Bc5Entry[kHistory]);
    const Bc5Entry zero{};
    for (size_t off = 0; off < dstLen; off += kStrip * 16) {
        const size_t n = (dstLen - off < kStrip * 16 ? dstLen - off : kStrip * 16) / 16;
        if (const char* e = lanes_strip<12, 2, 24>(t, BC5_WIDTHS, lanes, src, srcLen, src_pos, recs, n)) return e;
        for (size_t k = 0; k < n; k++) {
            const uint8_t* s = recs[k];
            uint8_t* out = dst + off + k * 16;
            const size_t i = block_base + k;
            size_t epr, ixr;
            references_paired(s, epr, ixr);
            const uint8_t* er = pick(i, epr, history.get(), t.bc5, zero).ep;
            const Bc5Entry& ir = pick(i, ixr, history.get(), t.bc5, zero);
            Bc5Entry e;
            for (int c = 0; c < 4; c++) e.ep[c] = (uint8_t)(er[c] + zz_u8(s[4 + c]));
            e.ix0 = swar_add3(ir.ix0, pairs_packed(t.rank5_pair, s + 8));
            e.ix1 = swar_add3(ir.ix1, pairs_packed(t.rank5_pair, s + 16));
            history[i & (kHistory - 1)] = e;
            write_bc4_alpha(e.ep[0], e.ep[1], e.ix0, out);
            write_bc4_alpha(e.ep[2], e.ep[3], e.ix1, out + 8);
        }
        block_base += n;
    }
    return nullptr;
}

// Little-endian bit writer for one 128-bit block.
struct Bits {
    uint64_t lo = 0, hi = 0;
    uint32_t at = 0;
    void put(uint64_t value, uint32_t n) {
        if (n > 0) put_unmasked(value & ((1ull << n) - 1), n);
    }
    void put_unmasked(uint64_t value, uint32_t n) {
        const uint32_t a = at;
        if (a < 64) {
            lo |= value << a;
            hi |= (value >> 1) >> (63 - a);
        } else if (a < 128) {
            hi |= value << (a - 64);
        }
        at = a + n;
    }
    void write_to(uint8_t* out) const {
        put_le64(out, lo);
        put_le64(out + 8, hi);
    }
};

// 16 signed index values from 8 packed nibble bytes (first 6 odd-first, last 2 even-first) plus
// the reference indices.
inline void decode_index_set(const uint8_t bytes[8], uint8_t bits, const int16_t* ref_ix, uint8_t ref_bits, int16_t* dst) {
    const uint32_t sh = 16 - (uint32_t)bits;
    int16_t raw[16];
    for (int k = 0; k < 6; k++) {
        raw[2 * k] = spread().nib[bytes[k]][1];
        raw[2 * k + 1] = spread().nib[bytes[k]][0];
    }
    for (int k = 6; k < 8; k++) {
        raw[2 * k] = spread().nib[bytes[k]][0];
        raw[2 * k + 1] = spread().nib[bytes[k]][1];
    }
    if (ref_bits == 0 || ref_bits > 16) {
        for (int p = 0; p < 16; p++) dst[p] = (int16_t)((int16_t)(uint16_t)((uint16_t)raw[p] << sh) >> sh);
    } else if (ref_bits == bits) {
        for (int p = 0; p < 16; p++) {
            const uint16_t sum = (uint16_t)((uint16_t)((uint16_t)raw[p] + (uint16_t)ref_ix[p]) << sh);
            dst[p] = (int16_t)((int16_t)sum >> sh);
        }
    } else {
        const uint32_t ref_sh = 16 - (uint32_t)ref_bits;
        for (int p = 0; p < 16; p++) {
            const uint16_t sum = (uint16_t)((uint16_t)((uint16_t)raw[p] << sh) + (uint16_t)((uint16_t)ref_ix[p] << ref_sh));
            dst[p] = (int16_t)((int16_t)sum >> sh);
        }
    }
}

inline void bc7_pack_indices(Bits& w, const int16_t* ix, uint32_t bits, uint16_t anchor_mask) {
    const uint64_t mask_full = (1ull << bits) - 1, mask_short = mask_full >> 1;
    if (w.at >= 64 && w.at + 15 * bits < 128) {
        uint64_t hi = w.hi;
        uint32_t shift = w.at - 64;
        for (int p = 0; p < 16; p++) {
            const uint32_t sh = (anchor_mask >> p) & 1;
            hi |= ((uint64_t)(uint16_t)ix[p] & (sh ? mask_short : mask_full)) << shift;
            shift += bits - sh;
        }
        w.hi = hi;
        w.at = shift + 64;
    } else {
        for (int p = 0; p < 16; p++) {
            const uint32_t sh = (anchor_mask >> p) & 1;
            w.put_unmasked((uint64_t)(uint16_t)ix[p] & (sh ? mask_short : mask_full), bits - sh);
        }
    }
}

inline void bc7_pack(const Bc7Ep& ep, const Bc7Ix& ix, const Ctrl7Meta& meta, uint8_t* out) {
    const size_t subsets = meta.subsets;
    Bits w;
    w.lo = meta.header_bits;
    w.at = meta.header_len;
    for (int oi = 0; oi < 4; oi++) {
        const size_t ch = meta.order[oi];
        const uint32_t p = meta.prec[ch];
        if (p == 0) continue;
        const uint32_t drop = (ch == 0 && meta.has_pbits) ? 1 : 0;
        const uint32_t shift = 16 - p + drop, n = p - drop;
        const size_t col = 2 * ch;
        for (size_t row = 0; row < subsets; row++) {
            w.put_unmasked((uint64_t)(ep.rows[row][col] >> shift), n);
            w.put_unmasked((uint64_t)(ep.rows[row][col + 1] >> shift), n);
        }
    }
    if (meta.mode == 1) {
        const uint32_t sh0 = 16 - (uint32_t)meta.prec[0];
        for (size_t row = 0; row < subsets; row++) w.put_unmasked((uint64_t)((ep.rows[row][0] >> sh0) & 1), 1);
    } else if (meta.has_pbits) {
        const uint32_t sh0 = 16 - (uint32_t)meta.prec[0];
        for (size_t row = 0; row < subsets; row++) {
            w.put_unmasked((uint64_t)((ep.rows[row][0] >> sh0) & 1), 1);
            w.put_unmasked((uint64_t)((ep.rows[row][1] >> sh0) & 1), 1);
        }
    }
    if (meta.mode == 4) {
        bc7_pack_indices(w, ix.ix[1], ix.bits[1], meta.anchor_mask);
        bc7_pack_indices(w, ix.ix[0], ix.bits[0], meta.anchor_mask);
    } else if (meta.mode == 5) {
        bc7_pack_indices(w, ix.ix[0], ix.bits[0], meta.anchor_mask);
        bc7_pack_indices(w, ix.ix[1], ix.bits[1], meta.anchor_mask);
    } else {
        bc7_pack_indices(w, ix.ix[0], ix.bits[0], meta.anchor_mask);
    }
    w.write_to(out);
}

inline const char* decode_bc7(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, const Tables& t) {
    Lane lanes[16];
    for (Lane& l : lanes) l.remaining = dstLen / 16 * 2;
    size_t src_pos = 0, block_base = 0;
    auto recs = strip_buffer<32>();
    std::unique_ptr<Bc7Pair[]> history(new Bc7Pair[kHistory]);
    const Bc7Pair zero{};
    for (size_t off = 0; off < dstLen; off += kStrip * 16) {
        const size_t n = (dstLen - off < kStrip * 16 ? dstLen - off : kStrip * 16) / 16;
        if (const char* e = lanes_strip<16, 2, 32>(t, BC7_WIDTHS, lanes, src, srcLen, src_pos, recs, n)) return e;
        for (size_t k = 0; k < n; k++) {
            const uint8_t* s = recs[k];
            const size_t i = block_base + k;
            size_t epr, ixr;
            references_paired(s, epr, ixr);
            const Ctrl7Meta& meta = t.ctrl7_meta[((size_t)(s[31] & 15) << 5) | (size_t)(s[30] & 31)];
            if (meta.ctrl == 0) return "unused BC7 control code";
            const size_t subsets = meta.subsets, columns = meta.columns;
            const uint8_t* prec = meta.prec;
            const Bc7Ep& r = pick(i, epr, history.get(), t.bc7, zero).ep;
            Bc7Ep ep;
            ep.ctrl = meta.ctrl;
            // Rows the reference lacks build on its first row.
            const size_t rsub = (size_t)((r.ctrl & 0xff) >> 6);
            const size_t common = subsets < rsub ? subsets : rsub;
            if (subsets == 1) {
                for (size_t c = 0; c < columns; c++) {
                    const uint32_t p = prec[c / 2];
                    if (p == 0) continue;
                    const uint32_t sh = 16 - p;
                    const uint16_t mask = (uint16_t)(0xffffu << sh);
                    ep.rows[0][c] = (uint16_t)((r.rows[0][c] & mask) + (uint16_t)(zz_u16(s[4 + c]) << sh));
                }
            } else if (subsets == 2) {
                const size_t r1 = common >= 2 ? 1 : 0;
                for (size_t c = 0; c < columns; c++) {
                    const uint32_t p = prec[c / 2];
                    if (p == 0) continue;
                    const uint32_t sh = 16 - p;
                    const uint16_t mask = (uint16_t)(0xffffu << sh);
                    ep.rows[0][c] = (uint16_t)((r.rows[0][c] & mask) + (uint16_t)(zz_u16(s[4 + c]) << sh));
                    ep.rows[1][c] = (uint16_t)((r.rows[r1][c] & mask) + (uint16_t)(zz_u16(s[12 + c]) << sh));
                }
            } else if (subsets == 3) {
                const size_t r1 = common >= 2 ? 1 : 0, r2 = common >= 3 ? 2 : 0;
                const uint8_t s0[8] = {s[4], s[5], s[6], s[7], s[8], s[9], 0, 0};
                const uint8_t s1[8] = {s[12], s[13], s[14], s[15], s[16], s[17], 0, 0};
                const uint8_t s2[8] = {s[20], s[21], s[10], s[11], s[18], s[19], 0, 0};
                for (size_t c = 0; c < columns; c++) {
                    const uint32_t p = prec[c / 2];
                    if (p == 0) continue;
                    const uint32_t sh = 16 - p;
                    const uint16_t mask = (uint16_t)(0xffffu << sh);
                    ep.rows[0][c] = (uint16_t)((r.rows[0][c] & mask) + (uint16_t)(zz_u16(s0[c]) << sh));
                    ep.rows[1][c] = (uint16_t)((r.rows[r1][c] & mask) + (uint16_t)(zz_u16(s1[c]) << sh));
                    ep.rows[2][c] = (uint16_t)((r.rows[r2][c] & mask) + (uint16_t)(zz_u16(s2[c]) << sh));
                }
            }
            const uint8_t* bits = meta.idx_bits;
            const Bc7Ix& rx = pick(i, ixr, history.get(), t.bc7, zero).ix;
            Bc7Ix ix;
            ix.bits[0] = bits[0];
            ix.bits[1] = bits[1];
            if (bits[0] != 0) {
                const uint8_t b8[8] = {s[22], s[23], s[24], s[25], s[26], s[27], s[28], s[29]};
                decode_index_set(b8, bits[0], rx.ix[0], rx.bits[0], ix.ix[0]);
            }
            if (bits[1] != 0) {
                const uint8_t b8[8] = {s[12], s[13], s[14], s[15], s[16], s[17], s[20], s[21]};
                decode_index_set(b8, bits[1], rx.ix[1], rx.bits[1], ix.ix[1]);
            }
            Bc7Pair& slot = history[i & (kHistory - 1)];
            slot.ep.ctrl = ep.ctrl;
            if (subsets == 0) memset(slot.ep.rows[0], 0, sizeof(slot.ep.rows[0]));
            else if (subsets == 1) memcpy(slot.ep.rows[0], ep.rows[0], sizeof(ep.rows[0]));
            else if (subsets == 2) memcpy(slot.ep.rows, ep.rows, sizeof(ep.rows[0]) * 2);
            else memcpy(slot.ep.rows, ep.rows, sizeof(ep.rows));
            slot.ix.bits[0] = ix.bits[0];
            slot.ix.bits[1] = ix.bits[1];
            if (bits[0] != 0) memcpy(slot.ix.ix[0], ix.ix[0], sizeof(ix.ix[0]));
            if (bits[1] != 0) memcpy(slot.ix.ix[1], ix.ix[1], sizeof(ix.ix[1]));
            bc7_pack(ep, ix, meta, dst + off + k * 16);
        }
        block_base += n;
    }
    return nullptr;
}

// BC6H.
constexpr uint8_t BC6_BITS[15][4] = {{0, 0, 0, 0}, {10, 5, 5, 5}, {7, 6, 6, 6}, {11, 5, 4, 4}, {11, 4, 5, 4},
                                     {11, 4, 4, 5}, {9, 5, 5, 5}, {8, 6, 5, 5}, {8, 5, 6, 5}, {8, 5, 5, 6},
                                     {6, 6, 6, 6}, {10, 10, 10, 10}, {11, 9, 9, 9}, {12, 8, 8, 8}, {16, 4, 4, 4}};
constexpr uint64_t BC6_CODE[15] = {0, 0, 1, 2, 6, 10, 14, 18, 22, 26, 30, 3, 7, 11, 15};
constexpr uint32_t BC6_CODE_LEN[15] = {0, 2, 2, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
struct Run { uint8_t ch, ep, first, len; };  // ch 3: the partition
constexpr uint8_t R = 0, G = 1, B = 2;
#define LH_D {3, 0, 0, 5}
constexpr Run L1[] = {{G, 2, 4, 1}, {B, 2, 4, 1}, {B, 3, 4, 1}, {R, 0, 0, 10}, {G, 0, 0, 10}, {B, 0, 0, 10}, {R, 1, 0, 5}, {G, 3, 4, 1}, {G, 2, 0, 4}, {G, 1, 0, 5}, {B, 3, 0, 1}, {G, 3, 0, 4}, {B, 1, 0, 5}, {B, 3, 1, 1}, {B, 2, 0, 4}, {R, 2, 0, 5}, {B, 3, 2, 1}, {R, 3, 0, 5}, {B, 3, 3, 1}, LH_D};
constexpr Run L2[] = {{G, 2, 5, 1}, {G, 3, 4, 1}, {G, 3, 5, 1}, {R, 0, 0, 7}, {B, 3, 0, 1}, {B, 3, 1, 1}, {B, 2, 4, 1}, {G, 0, 0, 7}, {B, 2, 5, 1}, {B, 3, 2, 1}, {G, 2, 4, 1}, {B, 0, 0, 7}, {B, 3, 3, 1}, {B, 3, 5, 1}, {B, 3, 4, 1}, {R, 1, 0, 6}, {G, 2, 0, 4}, {G, 1, 0, 6}, {G, 3, 0, 4}, {B, 1, 0, 6}, {B, 2, 0, 4}, {R, 2, 0, 6}, {R, 3, 0, 6}, LH_D};
constexpr Run L3[] = {{R, 0, 0, 10}, {G, 0, 0, 10}, {B, 0, 0, 10}, {R, 1, 0, 5}, {R, 0, 10, 1}, {G, 2, 0, 4}, {G, 1, 0, 4}, {G, 0, 10, 1}, {B, 3, 0, 1}, {G, 3, 0, 4}, {B, 1, 0, 4}, {B, 0, 10, 1}, {B, 3, 1, 1}, {B, 2, 0, 4}, {R, 2, 0, 5}, {B, 3, 2, 1}, {R, 3, 0, 5}, {B, 3, 3, 1}, LH_D};
constexpr Run L4[] = {{R, 0, 0, 10}, {G, 0, 0, 10}, {B, 0, 0, 10}, {R, 1, 0, 4}, {R, 0, 10, 1}, {G, 3, 4, 1}, {G, 2, 0, 4}, {G, 1, 0, 5}, {G, 0, 10, 1}, {G, 3, 0, 4}, {B, 1, 0, 4}, {B, 0, 10, 1}, {B, 3, 1, 1}, {B, 2, 0, 4}, {R, 2, 0, 4}, {B, 3, 0, 1}, {B, 3, 2, 1}, {R, 3, 0, 4}, {G, 2, 4, 1}, {B, 3, 3, 1}, LH_D};
constexpr Run L5[] = {{R, 0, 0, 10}, {G, 0, 0, 10}, {B, 0, 0, 10}, {R, 1, 0, 4}, {R, 0, 10, 1}, {B, 2, 4, 1}, {G, 2, 0, 4}, {G, 1, 0, 4}, {G, 0, 10, 1}, {B, 3, 0, 1}, {G, 3, 0, 4}, {B, 1, 0, 5}, {B, 0, 10, 1}, {B, 2, 0, 4}, {R, 2, 0, 4}, {B, 3, 1, 1}, {B, 3, 2, 1}, {R, 3, 0, 4}, {B, 3, 4, 1}, {B, 3, 3, 1}, LH_D};
constexpr Run L6[] = {{R, 0, 0, 9}, {B, 2, 4, 1}, {G, 0, 0, 9}, {G, 2, 4, 1}, {B, 0, 0, 9}, {B, 3, 4, 1}, {R, 1, 0, 5}, {G, 3, 4, 1}, {G, 2, 0, 4}, {G, 1, 0, 5}, {B, 3, 0, 1}, {G, 3, 0, 4}, {B, 1, 0, 5}, {B, 3, 1, 1}, {B, 2, 0, 4}, {R, 2, 0, 5}, {B, 3, 2, 1}, {R, 3, 0, 5}, {B, 3, 3, 1}, LH_D};
constexpr Run L7[] = {{R, 0, 0, 8}, {G, 3, 4, 1}, {B, 2, 4, 1}, {G, 0, 0, 8}, {B, 3, 2, 1}, {G, 2, 4, 1}, {B, 0, 0, 8}, {B, 3, 3, 1}, {B, 3, 4, 1}, {R, 1, 0, 6}, {G, 2, 0, 4}, {G, 1, 0, 5}, {B, 3, 0, 1}, {G, 3, 0, 4}, {B, 1, 0, 5}, {B, 3, 1, 1}, {B, 2, 0, 4}, {R, 2, 0, 6}, {R, 3, 0, 6}, LH_D};
constexpr Run L8[] = {{R, 0, 0, 8}, {B, 3, 0, 1}, {B, 2, 4, 1}, {G, 0, 0, 8}, {G, 2, 5, 1}, {G, 2, 4, 1}, {B, 0, 0, 8}, {G, 3, 5, 1}, {B, 3, 4, 1}, {R, 1, 0, 5}, {G, 3, 4, 1}, {G, 2, 0, 4}, {G, 1, 0, 6}, {G, 3, 0, 4}, {B, 1, 0, 5}, {B, 3, 1, 1}, {B, 2, 0, 4}, {R, 2, 0, 5}, {B, 3, 2, 1}, {R, 3, 0, 5}, {B, 3, 3, 1}, LH_D};
constexpr Run L9[] = {{R, 0, 0, 8}, {B, 3, 1, 1}, {B, 2, 4, 1}, {G, 0, 0, 8}, {B, 2, 5, 1}, {G, 2, 4, 1}, {B, 0, 0, 8}, {B, 3, 5, 1}, {B, 3, 4, 1}, {R, 1, 0, 5}, {G, 3, 4, 1}, {G, 2, 0, 4}, {G, 1, 0, 5}, {B, 3, 0, 1}, {G, 3, 0, 4}, {B, 1, 0, 6}, {B, 2, 0, 4}, {R, 2, 0, 5}, {B, 3, 2, 1}, {R, 3, 0, 5}, {B, 3, 3, 1}, LH_D};
constexpr Run L10[] = {{R, 0, 0, 6}, {G, 3, 4, 1}, {B, 3, 0, 1}, {B, 3, 1, 1}, {B, 2, 4, 1}, {G, 0, 0, 6}, {G, 2, 5, 1}, {B, 2, 5, 1}, {B, 3, 2, 1}, {G, 2, 4, 1}, {B, 0, 0, 6}, {G, 3, 5, 1}, {B, 3, 3, 1}, {B, 3, 5, 1}, {B, 3, 4, 1}, {R, 1, 0, 6}, {G, 2, 0, 4}, {G, 1, 0, 6}, {G, 3, 0, 4}, {B, 1, 0, 6}, {B, 2, 0, 4}, {R, 2, 0, 6}, {R, 3, 0, 6}, LH_D};
constexpr Run L11[] = {{R, 0, 0, 10}, {G, 0, 0, 10}, {B, 0, 0, 10}, {R, 1, 0, 10}, {G, 1, 0, 10}, {B, 1, 0, 10}};
constexpr Run L12[] = {{R, 0, 0, 10}, {G, 0, 0, 10}, {B, 0, 0, 10}, {R, 1, 0, 9}, {R, 0, 10, 1}, {G, 1, 0, 9}, {G, 0, 10, 1}, {B, 1, 0, 9}, {B, 0, 10, 1}};
constexpr Run L13[] = {{R, 0, 0, 10}, {G, 0, 0, 10}, {B, 0, 0, 10}, {R, 1, 0, 8}, {R, 0, 10, 2}, {G, 1, 0, 8}, {G, 0, 10, 2}, {B, 1, 0, 8}, {B, 0, 10, 2}};
constexpr Run L14[] = {{R, 0, 0, 10}, {G, 0, 0, 10}, {B, 0, 0, 10}, {R, 1, 0, 4}, {R, 0, 10, 6}, {G, 1, 0, 4}, {G, 0, 10, 6}, {B, 1, 0, 4}, {B, 0, 10, 6}};
#undef LH_D
struct Layout6 { const Run* runs; size_t n; };
template <size_t N> constexpr Layout6 lay(const Run (&r)[N]) { return {r, N}; }
constexpr Layout6 BC6_LAYOUT[15] = {{nullptr, 0}, lay(L1), lay(L2), lay(L3), lay(L4), lay(L5), lay(L6), lay(L7),
                                    lay(L8), lay(L9), lay(L10), lay(L11), lay(L12), lay(L13), lay(L14)};
inline uint8_t bc6_index_bits(uint8_t mode) { return mode >= 1 && mode <= 10 ? 3 : mode >= 11 && mode <= 14 ? 4 : 0; }

inline const char* decode_bc6(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, const Tables& t) {
    Lane lanes[16];
    for (Lane& l : lanes) l.remaining = dstLen / 16 * 2;
    size_t src_pos = 0, block_base = 0;
    auto recs = strip_buffer<32>();
    std::unique_ptr<Bc6Pair[]> history(new Bc6Pair[kHistory]);
    Bc6Pair zero{};
    zero.ix.mode = 11;
    auto z = [](uint16_t v) { return (uint16_t)((v >> 1) ^ (uint16_t)(0u - (uint16_t)(v & 1u))); };
    for (size_t off = 0; off < dstLen; off += kStrip * 16) {
        const size_t n = (dstLen - off < kStrip * 16 ? dstLen - off : kStrip * 16) / 16;
        if (const char* e = lanes_strip<16, 2, 32>(t, BC6_WIDTHS, lanes, src, srcLen, src_pos, recs, n)) return e;
        for (size_t k = 0; k < n; k++) {
            const uint8_t* s = recs[k];
            const size_t i = block_base + k;
            size_t epr, ixr;
            references_paired(s, epr, ixr);
            const uint8_t mode = (uint8_t)(s[30] + 1);
            if (mode < 1 || mode > 14) return "BC6H mode out of range";
            const bool two = mode < 11;
            uint32_t shift[4];
            for (int c = 0; c < 4; c++) shift[c] = 16 - (uint32_t)BC6_BITS[mode][c];
            const uint16_t e0[3] = {z(wide(s[4], s[5])), z(wide(s[6], s[7])), z(wide(s[8], s[9]))};
            const uint16_t e1[3] = {z(wide(s[10], s[11])), z(wide(s[12], s[13])), z(wide(s[14], s[15]))};
            const Bc6Ep& r = pick(i, epr, history.get(), t.bc6, zero).ep;
            Bc6Ep ep;
            const uint16_t m0 = (uint16_t)(0xffffu << shift[0]);
            const uint16_t m1[3] = {(uint16_t)(0xffffu << shift[1]), (uint16_t)(0xffffu << shift[2]), (uint16_t)(0xffffu << shift[3])};
            for (int c = 0; c < 3; c++) {
                ep.e[0][c] = (uint16_t)((uint16_t)(r.e[0][c] + (uint16_t)(e0[c] << shift[0])) & m0);
                ep.e[1][c] = (uint16_t)((uint16_t)(r.e[1][c] + (uint16_t)(e1[c] << shift[1 + c])) & m1[c]);
            }
            if (two) {
                const uint16_t e2[3] = {z(s[16]), z(s[18]), z(s[20])};
                const uint16_t e3[3] = {z(s[17]), z(s[19]), z(s[21])};
                for (int c = 0; c < 3; c++) {
                    ep.e[2][c] = (uint16_t)((uint16_t)(r.e[2][c] + (uint16_t)(e2[c] << shift[1 + c])) & m1[c]);
                    ep.e[3][c] = (uint16_t)((uint16_t)(r.e[3][c] + (uint16_t)(e3[c] << shift[1 + c])) & m1[c]);
                }
            } else {
                for (int c = 0; c < 3; c++) ep.e[2][c] = (uint16_t)((uint16_t)(ep.e[0][c] >> shift[0]) << shift[1]);
                memcpy(ep.e[3], ep.e[1], sizeof(ep.e[1]));
            }
            const Bc6Ix& rx = pick(i, ixr, history.get(), t.bc6, zero).ix;
            const uint8_t bits = bc6_index_bits(mode);
            Bc6Ix ix;
            ix.mode = mode;
            const uint8_t b8[8] = {s[22], s[23], s[24], s[25], s[26], s[27], s[28], s[29]};
            decode_index_set(b8, bits, rx.ix, bc6_index_bits(rx.mode), ix.ix);
            history[i & (kHistory - 1)] = Bc6Pair{ep, ix};
            uint64_t f[4][3];
            for (int c = 0; c < 3; c++) {
                f[0][c] = (uint64_t)((uint16_t)(ep.e[0][c] ^ 0x8000) >> shift[0]);
                for (int e = 1; e < 4; e++) f[e][c] = (uint64_t)((uint16_t)(ep.e[e][c] ^ 0x8000) >> shift[1 + c]);
            }
            Bits w;
            w.lo = BC6_CODE[mode];
            w.at = BC6_CODE_LEN[mode];
            const uint8_t part = s[31] & 31;
            const Layout6& L = BC6_LAYOUT[mode];
            for (size_t q = 0; q < L.n; q++) {
                const Run& run = L.runs[q];
                if (run.ch == 3) w.put_unmasked(part, 5);
                else w.put(f[run.ep][run.ch] >> run.first, run.len);
            }
            // In all modes w.at is 82 (two subsets) or 65 (one): every index lands in w.hi.
            const uint16_t anchor = two ? (uint16_t)(1u | (1u << ANCHOR2[part])) : (uint16_t)1;
            const uint16_t bias = (uint16_t)(1u << (bits - 1));
            uint64_t hi = w.hi;
            uint32_t sh = w.at - 64;
            for (int p = 0; p < 16; p++) {
                const uint32_t nb = (uint32_t)bits - ((anchor >> p) & 1u);
                const uint64_t v = (uint64_t)(uint16_t)((uint16_t)ix.ix[p] + bias) & ((1ull << nb) - 1);
                hi |= v << sh;
                sh += nb;
            }
            w.hi = hi;
            w.write_to(dst + off + k * 16);
        }
        block_base += n;
    }
    return nullptr;
}
}  // namespace detail

// Unpacks src (BC number bc, 1 through 7) into dst, whose length gives the block count. The
// stream carries no size: zero padding may follow. Returns nullptr, or why it failed (earlier
// strips may already have been written).
inline const char* decode(unsigned bc, const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen,
                          const Tables& t = Tables::builtin()) {
    if (t.error) return t.error;
    size_t block;
    switch (bc) {
        case 1: case 4: block = 8; break;
        case 2: case 3: case 5: case 6: case 7: block = 16; break;
        default: return "unsupported BC format";
    }
    if (dstLen == 0 || dstLen % block) return "destination is not a whole number of blocks";
    switch (bc) {
        case 1: return detail::decode_bc1(src, srcLen, dst, dstLen, t);
        case 2: return detail::decode_bc2(src, srcLen, dst, dstLen, t);
        case 3: return detail::decode_bc3(src, srcLen, dst, dstLen, t);
        case 4: return detail::decode_bc4(src, srcLen, dst, dstLen, t);
        case 5: return detail::decode_bc5(src, srcLen, dst, dstLen, t);
        case 6: return detail::decode_bc6(src, srcLen, dst, dstLen, t);
        default: return detail::decode_bc7(src, srcLen, dst, dstLen, t);
    }
}

}  // namespace lh::bcpack
