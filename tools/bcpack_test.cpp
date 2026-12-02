// Runs VIctory's 1,076 BCPack golden cases (crates/victory-formats/src/bcpack_goldens) against
// common/bcpack.h, with its checks: exact output hash, no writes outside the destination, and for
// "-request" cases: truncated input fails, zero padding passes, a nonzero tail fails.
//   python3 tools/bcpack_goldens_to_inc.py <victory>/crates/victory-formats/src > /tmp/cases.inc
//   clang++ -std=c++17 -O2 -Icommon -I/tmp tools/bcpack_test.cpp -o /tmp/bt && /tmp/bt
#include "bcpack.h"
#include <cstdio>
#include <string>
#include <vector>
struct Case { unsigned bc; const char* name; size_t size; uint64_t hash; const char* packed; };
static const Case kCases[] = {
#include "cases.inc"
};
static std::vector<uint8_t> hex(const char* s) {
    std::vector<uint8_t> v;
    for (size_t i = 0; s[i] && s[i + 1]; i += 2) v.push_back((uint8_t)std::stoul(std::string(s + i, 2), nullptr, 16));
    return v;
}
static uint64_t fnv(const uint8_t* b, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
int main() {
    const auto& t = lh::bcpack::Tables::builtin();
    if (t.error) { printf("tables: %s\n", t.error); return 1; }
    int ok = 0, bad = 0;
    for (const Case& c : kCases) {
        std::vector<uint8_t> packed = hex(c.packed);
        std::vector<uint8_t> guarded(c.size + 32, 0xa5);
        const char* e = lh::bcpack::decode(c.bc, packed.data(), packed.size(), guarded.data() + 16, c.size, t);
        bool good = !e && fnv(guarded.data() + 16, c.size) == c.hash;
        for (size_t i = 0; i < 16; i++) good = good && guarded[i] == 0xa5 && guarded[16 + c.size + i] == 0xa5;
        std::string name = c.name;
        if (good && name.size() >= 8 && name.compare(name.size() - 8, 8, "-request") == 0) {
            for (size_t cut : {(size_t)0, (size_t)1, packed.size() / 2})
                if (!lh::bcpack::decode(c.bc, packed.data(), cut, guarded.data() + 16, c.size, t)) { good = false; printf("%s: truncated at %zu accepted\n", c.name, cut); }
            std::vector<uint8_t> padded = packed;
            padded.insert(padded.end(), 8, 0);
            if (lh::bcpack::decode(c.bc, padded.data(), padded.size(), guarded.data() + 16, c.size, t) ||
                fnv(guarded.data() + 16, c.size) != c.hash) { good = false; printf("%s: zero padding refused\n", c.name); }
            padded.push_back(0xff);
            if (!lh::bcpack::decode(c.bc, padded.data(), padded.size(), guarded.data() + 16, c.size, t)) { good = false; printf("%s: nonzero tail accepted\n", c.name); }
        }
        if (good) ok++;
        else { bad++; if (bad <= 20) printf("FAIL bc%u %s: %s\n", c.bc, c.name, e ? e : "wrong output"); }
    }
    printf("%d passed, %d failed\n", ok, bad);
    return bad != 0;
}
