// inflate.h - small, self-contained DEFLATE decoder (RFC 1951), with zlib (RFC 1950) and gzip
// wrappers detected automatically. Used for DirectStorage requests whose compression format is
// zlib. Written from the RFC; decodes into a caller-provided buffer of known size and never
// writes past it. Header-only.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lh {

namespace inflate_detail {

struct Bits {
    const uint8_t* src;
    size_t len, pos;
    uint32_t buf;
    int cnt;
    bool err;
    int need(int n) {  // read n bits (n <= 16), LSB first
        uint32_t v = buf;
        while (cnt < n) {
            if (pos >= len) { err = true; return 0; }
            v |= (uint32_t)src[pos++] << cnt;
            cnt += 8;
        }
        buf = v >> n;
        cnt -= n;
        return (int)(v & ((1u << n) - 1));
    }
};

struct Huff {
    short count[16];
    short symbol[288];
};

// Build canonical Huffman decoding tables. Returns 0 if complete, >0 incomplete, <0 over-subscribed.
inline int build(Huff& h, const short* lengths, int n) {
    for (int i = 0; i < 16; i++) h.count[i] = 0;
    for (int s = 0; s < n; s++) h.count[lengths[s]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len < 16; len++) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left;
    }
    short offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = offs[len] + h.count[len];
    for (int s = 0; s < n; s++)
        if (lengths[s] != 0) h.symbol[offs[lengths[s]]++] = (short)s;
    return left;
}

inline int decode(Bits& b, const Huff& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= b.need(1);
        if (b.err) return -1;
        int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static const short kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                   35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const short kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const short kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const short kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

inline bool codes(Bits& b, uint8_t* out, size_t outlen, size_t& o, const Huff& lit, const Huff& dist) {
    for (;;) {
        int sym = decode(b, lit);
        if (sym < 0) return false;
        if (sym < 256) {
            if (o >= outlen) return false;
            out[o++] = (uint8_t)sym;
        } else if (sym == 256) {
            return true;
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            int len = kLenBase[sym] + b.need(kLenExtra[sym]);
            int ds = decode(b, dist);
            if (ds < 0 || ds >= 30 || b.err) return false;
            size_t d = (size_t)kDistBase[ds] + (size_t)b.need(kDistExtra[ds]);
            if (b.err || d > o || o + (size_t)len > outlen) return false;
            for (int i = 0; i < len; i++, o++) out[o] = out[o - d];
        }
    }
}

}  // namespace inflate_detail

// Raw DEFLATE. Returns true on success; *written receives the number of bytes produced.
inline bool inflate_raw(const uint8_t* src, size_t srclen, uint8_t* dst, size_t dstlen, size_t* written) {
    using namespace inflate_detail;
    Bits b{src, srclen, 0, 0, 0, false};
    size_t o = 0;
    int last;
    do {
        last = b.need(1);
        int type = b.need(2);
        if (b.err) return false;
        if (type == 0) {  // stored
            b.buf = 0;
            b.cnt = 0;
            if (b.pos + 4 > b.len) return false;
            unsigned len = src[b.pos] | (src[b.pos + 1] << 8);
            unsigned nlen = src[b.pos + 2] | (src[b.pos + 3] << 8);
            b.pos += 4;
            if (len != (~nlen & 0xFFFF) || b.pos + len > b.len || o + len > dstlen) return false;
            memcpy(dst + o, src + b.pos, len);
            b.pos += len;
            o += len;
        } else if (type == 1) {  // fixed Huffman
            struct Fixed {
                Huff lit, dist;
                Fixed() {
                    short l[288];
                    int s = 0;
                    for (; s < 144; s++) l[s] = 8;
                    for (; s < 256; s++) l[s] = 9;
                    for (; s < 280; s++) l[s] = 7;
                    for (; s < 288; s++) l[s] = 8;
                    build(lit, l, 288);
                    for (s = 0; s < 30; s++) l[s] = 5;
                    build(dist, l, 30);
                }
            };
            static const Fixed fixed;  // C++11 guarantees thread-safe one-time construction
            const Huff& lit = fixed.lit;
            const Huff& dist = fixed.dist;
            if (!codes(b, dst, dstlen, o, lit, dist)) return false;
        } else if (type == 2) {  // dynamic Huffman
            static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            int nlen = b.need(5) + 257, ndist = b.need(5) + 1, ncode = b.need(4) + 4;
            if (b.err || nlen > 286 || ndist > 30) return false;
            short lengths[320];
            int i = 0;
            for (; i < ncode; i++) lengths[order[i]] = (short)b.need(3);
            for (; i < 19; i++) lengths[order[i]] = 0;
            if (b.err) return false;
            Huff lencode, lit, dist;
            if (build(lencode, lengths, 19) != 0) return false;
            int idx = 0;
            while (idx < nlen + ndist) {
                int sym = decode(b, lencode);
                if (sym < 0) return false;
                if (sym < 16) {
                    lengths[idx++] = (short)sym;
                } else {
                    int len = 0, rep;
                    if (sym == 16) {
                        if (idx == 0) return false;
                        len = lengths[idx - 1];
                        rep = 3 + b.need(2);
                    } else if (sym == 17) {
                        rep = 3 + b.need(3);
                    } else {
                        rep = 11 + b.need(7);
                    }
                    if (b.err || idx + rep > nlen + ndist) return false;
                    while (rep--) lengths[idx++] = (short)len;
                }
            }
            if (lengths[256] == 0) return false;
            int err = build(lit, lengths, nlen);
            if (err < 0 || (err > 0 && nlen - lit.count[0] != 1)) return false;
            err = build(dist, lengths + nlen, ndist);
            if (err < 0 || (err > 0 && ndist - dist.count[0] != 1)) return false;
            if (!codes(b, dst, dstlen, o, lit, dist)) return false;
        } else {
            return false;
        }
    } while (!last);
    if (written) *written = o;
    return true;
}

// Detects a zlib (78 xx) or gzip (1F 8B) wrapper, otherwise treats the data as raw DEFLATE.
inline bool inflate_any(const uint8_t* src, size_t srclen, uint8_t* dst, size_t dstlen, size_t* written) {
    if (srclen >= 2 && (src[0] & 0x0F) == 8 && (src[0] >> 4) <= 7 && ((src[0] << 8) | src[1]) % 31 == 0 &&
        !(src[1] & 0x20))
        return inflate_raw(src + 2, srclen - 2, dst, dstlen, written);
    if (srclen >= 18 && src[0] == 0x1F && src[1] == 0x8B && src[2] == 8) {
        size_t p = 10;
        uint8_t flg = src[3];
        if (flg & 4) { if (p + 2 > srclen) return false; p += 2 + (src[p] | (src[p + 1] << 8)); }
        if (flg & 8) { while (p < srclen && src[p]) p++; p++; }
        if (flg & 16) { while (p < srclen && src[p]) p++; p++; }
        if (flg & 2) p += 2;
        if (p >= srclen) return false;
        return inflate_raw(src + p, srclen - p, dst, dstlen, written);
    }
    return inflate_raw(src, srclen, dst, dstlen, written);
}

}  // namespace lh
