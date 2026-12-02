// Linux unit test for common/cpucompat_core.h: builds code containing the real loop and
// INSERTQ byte patterns from the game, patches it, runs it, and checks the results.
//   clang++ -std=c++17 -O1 tools/test_cpucompat.cpp -o /tmp/tcc && /tmp/tcc
#include "../common/cpucompat_core.h"
#include <sys/mman.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
using namespace lh::cpucompat;

static uint8_t* g_mem;
static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

// Lay out code at g_mem+off, patch its CLZERO (at clz_off from code start), stub at g_mem+0x800.
static void* make_loop(const std::vector<uint8_t>& code, size_t clz, size_t off) {
    memset(g_mem, 0xCC, 0x1000);
    memcpy(g_mem + off, code.data(), code.size());
    const uint8_t *s, *e;
    uint8_t* c = g_mem + off + clz;
    if (!find_clzero_loop(c, &s, &e)) { printf("FAIL: loop not recognised\n"); fails++; return nullptr; }
    size_t n = build_clzero_stub(c, g_mem + 0x800);
    CHECK(n > 0, "stub build");
    CHECK(write_jump((uint8_t*)s, (size_t)(e - s), g_mem + 0x800), "jump write");
    return g_mem + off;
}

static void test_loop(const char* name, const std::vector<uint8_t>& code, size_t clz, size_t len, size_t misalign) {
    auto fn = (void (*)(uint8_t*))make_loop(code, clz, 0x100);
    if (!fn) return;
    alignas(64) static uint8_t buf[1024];
    memset(buf, 0xAA, sizeof buf);
    uint8_t* p = buf + 128 + misalign;
    fn(p);
    // Expected: same lines a real CLZERO loop would clear.
    alignas(64) static uint8_t ref[1024];
    memset(ref, 0xAA, sizeof ref);
    uintptr_t base = (uintptr_t)buf;
    for (uintptr_t a = (uintptr_t)p, endp = (uintptr_t)p + len;;) {  // do { clzero(a); a+=64 } while (a<end)
        uintptr_t line = a & ~(uintptr_t)63;
        memset(ref + (line - base), 0, 64);
        a += 64;
        if (!(a < endp)) break;
    }
    CHECK(memcmp(buf, ref, sizeof buf) == 0, "%s: memory differs", name);
    printf("%s ok\n", name);
}

static uint64_t run_insertq(const std::vector<uint8_t>& insn, uint64_t d, uint64_t s, int dreg, int sreg) {
    // movq xmm<d>, rdi ; movq xmm<s>, rsi ; <insn> ; movq rax, xmm<d> ; ret
    std::vector<uint8_t> code;
    auto movq_x_r = [&](int x, int r) {  // 66 REX.W 0F 6E /r : movq xmm, r64 (r: 7=rdi,6=rsi)
        code.push_back(0x66); code.push_back((uint8_t)(0x48 | ((x >> 3) << 2))); code.push_back(0x0F); code.push_back(0x6E);
        code.push_back((uint8_t)(0xC0 | ((x & 7) << 3) | r));
    };
    movq_x_r(sreg, 6);
    movq_x_r(dreg, 7);
    if (dreg == sreg) { code.pop_back(); code.resize(code.size() - 4); }  // same reg: only load d
    size_t at = code.size();
    code.insert(code.end(), insn.begin(), insn.end());
    code.push_back(0x66); code.push_back((uint8_t)(0x48 | ((dreg >> 3) << 2))); code.push_back(0x0F); code.push_back(0x7E);
    code.push_back((uint8_t)(0xC0 | ((dreg & 7) << 3) | 0));
    code.push_back(0xC3);
    memset(g_mem, 0xCC, 0x1000);
    memcpy(g_mem + 0x100, code.data(), code.size());
    Insertq q;
    decode_insertq(g_mem + 0x100 + at, &q);
    CHECK(build_insertq_stub(g_mem + 0x100 + at, g_mem + 0x800) > 0, "insertq stub");
    CHECK(write_jump(g_mem + 0x100 + at, q.size, g_mem + 0x800), "insertq jump");
    return ((uint64_t(*)(uint64_t, uint64_t))(g_mem + 0x100))(d, s);
}

int main() {
    g_mem = (uint8_t*)mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    // Shape A (game+0x4e8aa70): mov rax,rdi; lea r10,[rdi+N]; L: clzero; add rax,64; cmp rax,r10; jb L; ret
    for (size_t mis : {0, 8, 63}) {
        for (size_t len : {1, 64, 65, 200, 256}) {
            std::vector<uint8_t> a = {0x48, 0x89, 0xF8, 0x4C, 0x8D, 0x97};
            uint32_t n = (uint32_t)len; a.insert(a.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
            size_t clz = a.size();
            a.insert(a.end(), {0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40, 0x4C, 0x39, 0xD0, 0x72, 0xF4, 0xC3});
            char nm[64]; snprintf(nm, sizeof nm, "loop A len %zu mis %zu", len, mis);
            test_loop(nm, a, clz, len, mis);
            // Shape B (game+0x4e8ab53): mov r10,rdi; lea r11,[rdi+N]; L: mov rax,r10; add r10,64; clzero; cmp r10,r11; jb L
            std::vector<uint8_t> b = {0x49, 0x89, 0xFA, 0x4C, 0x8D, 0x9F};
            b.insert(b.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
            size_t clzb = b.size() + 7;
            b.insert(b.end(), {0x4C, 0x89, 0xD0, 0x49, 0x83, 0xC2, 0x40, 0x0F, 0x01, 0xFC, 0x4D, 0x39, 0xDA, 0x72, 0xF1, 0xC3});
            snprintf(nm, sizeof nm, "loop B len %zu mis %zu", len, mis);
            test_loop(nm, b, clzb, len, mis);
        }
    }
    // INSERTQ encodings taken from the game.
    struct { std::vector<uint8_t> insn; } cases[] = {
        {{0xF2, 0x44, 0x0F, 0x78, 0xCF, 0x08, 0x00}},  // insertq xmm9,xmm7,8,0
        {{0xF2, 0x44, 0x0F, 0x78, 0xC7, 0x18, 0x00}},  // insertq xmm8,xmm7,24,0
        {{0xF2, 0x45, 0x0F, 0x78, 0xDC, 0x10, 0x10}},  // insertq xmm11,xmm12,16,16
        {{0xF2, 0x0F, 0x78, 0xE5, 0x10, 0x30}},        // insertq xmm4,xmm5,16,48
        {{0xF2, 0x0F, 0x78, 0xC0, 0x08, 0x18}},        // insertq xmm0,xmm0,8,24
        {{0xF2, 0x0F, 0x78, 0xC1, 0x10, 0x10}},        // insertq xmm0,xmm1,16,16
    };
    uint64_t vals[][2] = {{0x0123456789ABCDEFull, 0xFEDCBA9876543210ull}, {~0ull, 0}, {0, ~0ull}, {0x1111222233334444ull, 0x5555666677778888ull}};
    for (auto& c : cases) {
        Insertq q;
        decode_insertq(c.insn.data(), &q);
        for (auto& v : vals) {
            uint64_t d = v[0], s = q.dst == q.src ? v[0] : v[1];
            uint64_t got = run_insertq(c.insn, d, s, q.dst, q.src);
            uint64_t want = insertq_value(d, s, q.len, q.idx);
            CHECK(got == want, "insertq xmm%d,xmm%d,%u,%u: got %016llx want %016llx", q.dst, q.src, q.len, q.idx,
                  (unsigned long long)got, (unsigned long long)want);
        }
        printf("insertq xmm%d,xmm%d,%u,%u ok\n", q.dst, q.src, q.len, q.idx);
    }
    printf(fails ? "%d FAILURES\n" : "all passed\n", fails);
    return fails != 0;
}
