// rect_gs.h - the geometry stage for the console's rectangle lists, made at run time.
//
// The console draws "rectangle lists" (list topology 17; pipelines of topology type 19): each
// rectangle comes as three corners of a screen-aligned rectangle and the hardware fills in the
// fourth. PC GPUs have no such primitive. VIctory (victory-shader emit/rect.rs, rect_list_gs)
// puts a geometry shader behind the translated vertex shader that receives each rectangle as a
// triangle and emits the whole rectangle as two triangles. This file makes the same shader:
// HLSL written from the translated vertex shader's output signature, compiled by Microsoft's
// shader compiler (dxcompiler.dll + dxil.dll from the Windows SDK, copied next to Lockhart).
//
// The algorithm, as rect.rs does it:
//   * The rectangle is "plain" when all three vertices have the same positive w and no two share
//     both x and y. Otherwise the three vertices stay the triangle they make.
//   * The corner is the first vertex i that shares x with one of the others and y with the other.
//     The fourth vertex lies opposite it: (a + c) - corner for the position and every float
//     output; integer outputs (and every output when there is no corner) are the first vertex's.
//   * Emitted: (v0, v1, third), cut, (v0, fifth, sixth), where for corner 0 that is
//     (v0,v1,v3)(v0,v3,v2), corner 1 (v0,v1,v2)(v0,v2,v3), otherwise (v0,v1,v2)(v0,v3,v1).
//     Both triangles start with v0, the vertex flat inputs come from.
// The shader's inputs and outputs must be the vertex shader's outputs register for register, so
// that it links with both neighbours. HLSL cannot place signature elements; the compiled
// shader's ISG1/OSG1 are compared with the vertex shader's OSG1 and the shader is used only if
// every element matches (name, index, system value, type, register, mask, stream).
// shortcut: a pixel shader that reads SV_PrimitiveID the vertex shader does not write is not
// provided for (VIctory adds it as one more output); such pipelines are refused and counted.
//
// Portable part (parsing, HLSL, comparison): no Windows headers, unit-testable anywhere.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace lh::rectgs {

// DXBC container part lookup: header "DXBC", digest[16], version, size, part count, offsets.
inline bool find_part(const uint8_t* c, size_t n, const char fourcc[4], const uint8_t** data, uint32_t* size) {
    if (!c || n < 32 || memcmp(c, "DXBC", 4) != 0) return false;
    uint32_t count;
    memcpy(&count, c + 28, 4);
    if (count > 64 || 32 + 4ull * count > n) return false;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t off;
        memcpy(&off, c + 32 + 4 * i, 4);
        if ((uint64_t)off + 8 > n) return false;
        if (memcmp(c + off, fourcc, 4) != 0) continue;
        uint32_t sz;
        memcpy(&sz, c + off + 4, 4);
        if ((uint64_t)off + 8 + sz > n) return false;
        *data = c + off + 8;
        *size = sz;
        return true;
    }
    return false;
}

// DxilProgramSignatureElement (ISG1/OSG1/PSG1): 32 bytes each, after {count, offset}.
struct SigEl {
    std::string name;
    uint32_t stream, index, sysValue, compType, reg, minPrecision;
    uint8_t mask;
};
enum : uint32_t { kSvUndefined = 0, kSvPosition = 1, kSvPrimitiveId = 7 };
enum : uint32_t { kCompUint32 = 1, kCompSint32 = 2, kCompFloat32 = 3 };

inline bool parse_signature(const uint8_t* container, size_t n, const char fourcc[4], std::vector<SigEl>* out) {
    const uint8_t* p;
    uint32_t size;
    out->clear();
    if (!find_part(container, n, fourcc, &p, &size)) return false;
    if (size < 8) return false;
    uint32_t count, offset;
    memcpy(&count, p, 4);
    memcpy(&offset, p + 4, 4);
    if (count > 256 || (uint64_t)offset + 32ull * count > size) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = p + offset + 32 * i;
        uint32_t w[6];
        memcpy(w, e, 24);
        SigEl s;
        s.stream = w[0];
        s.index = w[2];
        s.sysValue = w[3];
        s.compType = w[4];
        s.reg = w[5];
        s.mask = e[24];
        memcpy(&s.minPrecision, e + 28, 4);
        if (w[1] >= size) return false;
        const char* name = (const char*)p + w[1];
        size_t len = strnlen(name, size - w[1]);
        if (len == size - w[1]) return false;
        s.name.assign(name, len);
        out->push_back(s);
    }
    return true;
}

// Shader model (major, minor) from the DXIL part's program version: kind << 16 | major << 4 | minor.
inline bool shader_model(const uint8_t* container, size_t n, uint32_t* major, uint32_t* minor) {
    const uint8_t* p;
    uint32_t size;
    if (!find_part(container, n, "DXIL", &p, &size) || size < 4) return false;
    uint32_t v;
    memcpy(&v, p, 4);
    *major = (v >> 4) & 0xF;
    *minor = v & 0xF;
    return *major == 6;
}

inline bool ieq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        char x = a[i], y = b[i];
        if (x >= 'a' && x <= 'z') x = (char)(x - 32);
        if (y >= 'a' && y <= 'z') y = (char)(y - 32);
        if (x != y) return false;
    }
    return true;
}

// Every element alike, in order. `why` names the first difference.
inline bool same_signature(const std::vector<SigEl>& want, const std::vector<SigEl>& got, std::string* why) {
    if (want.size() != got.size()) {
        *why = "element count " + std::to_string(got.size()) + " instead of " + std::to_string(want.size());
        return false;
    }
    for (size_t i = 0; i < want.size(); i++) {
        const SigEl &a = want[i], &b = got[i];
        if (!ieq(a.name, b.name) || a.index != b.index || a.sysValue != b.sysValue || a.compType != b.compType ||
            a.reg != b.reg || a.mask != b.mask || a.stream != b.stream || a.minPrecision != b.minPrecision) {
            auto text = [](const SigEl& e) {
                char t[160];
                snprintf(t, sizeof(t), "%s%u: system value %u, type %u, register %u, mask 0x%x, stream %u", e.name.c_str(), e.index,
                         e.sysValue, e.compType, e.reg, e.mask, e.stream);
                return std::string(t);
            };
            *why = "element " + std::to_string(i) + " (" + text(a) + ") came out as " + text(b);
            return false;
        }
    }
    return true;
}

// The HLSL of the geometry stage for vertex outputs `outs`, or "" with `why` set.
inline std::string make_hlsl(const std::vector<SigEl>& outs, std::string* why) {
    int position = -1;
    std::string decl, fourth, third, fifth, sixth;
    for (size_t i = 0; i < outs.size(); i++) {
        const SigEl& e = outs[i];
        if (e.stream != 0 || e.minPrecision != 0) {
            *why = "output " + e.name + " is on another stream or of minimum precision";
            return "";
        }
        const char* base = e.compType == kCompFloat32 ? "float" : e.compType == kCompUint32 ? "uint"
                         : e.compType == kCompSint32 ? "int" : nullptr;
        if (!base) {
            *why = "output " + e.name + " has component type " + std::to_string(e.compType);
            return "";
        }
        // Contiguous components: the vector's width; where it starts is the packer's (checked after).
        const uint32_t m = e.mask;
        if (!m || m > 15) {
            *why = "output " + e.name + " has mask " + std::to_string(m);
            return "";
        }
        uint32_t lo = 0;
        while (!(m >> lo & 1)) lo++;
        uint32_t width = 0;
        while (lo + width < 4 && (m >> (lo + width) & 1)) width++;
        if ((m >> (lo + width)) != 0) {
            *why = "output " + e.name + " has non-contiguous mask " + std::to_string(m);
            return "";
        }
        if (e.name.empty() || (e.name.back() >= '0' && e.name.back() <= '9')) {
            *why = "output name '" + e.name + "' cannot be written as an HLSL semantic";
            return "";
        }
        for (char c : e.name)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
                *why = "output name '" + e.name + "' has unusual characters";
                return "";
            }
        if (e.sysValue == kSvPosition) {
            if (e.compType != kCompFloat32 || m != 15 || position >= 0) {
                *why = "the position is not one float4";
                return "";
            }
            position = (int)i;
        }
        const std::string m_ = "m" + std::to_string(i);
        std::string type = base;
        if (width > 1) type += std::to_string(width);
        std::string semantic = e.name;
        if (e.index) semantic += std::to_string(e.index);
        decl += "    " + type + " " + m_ + " : " + semantic + ";\n";
        if (e.compType == kCompFloat32)
            fourth += "    f." + m_ + " = c0 ? (v[1]." + m_ + " + v[2]." + m_ + ") - v[0]." + m_ + " : c1 ? (v[2]." + m_ +
                      " + v[0]." + m_ + ") - v[1]." + m_ + " : c2 ? (v[0]." + m_ + " + v[1]." + m_ + ") - v[2]." + m_ +
                      " : v[0]." + m_ + ";\n";
        else
            fourth += "    f." + m_ + " = v[0]." + m_ + ";\n";
        third += "    t3." + m_ + " = c0 ? f." + m_ + " : v[2]." + m_ + ";\n";
        fifth += "    t5." + m_ + " = c1 ? v[2]." + m_ + " : f." + m_ + ";\n";
        sixth += "    t6." + m_ + " = c1 ? f." + m_ + " : (c0 ? v[2]." + m_ + " : v[1]." + m_ + ");\n";
    }
    if (position < 0) {
        *why = "no SV_Position output";
        return "";
    }
    const std::string P = "m" + std::to_string(position);
    std::string h;
    h += "// Lockhart: rectangle-list geometry stage (after VIctory emit/rect.rs)\n";
    h += "struct V {\n" + decl + "};\n";
    h += "[maxvertexcount(6)]\n";
    h += "void main(triangle V v[3], inout TriangleStream<V> s) {\n";
    h += "    float4 p0 = v[0]." + P + ", p1 = v[1]." + P + ", p2 = v[2]." + P + ";\n";
    h += "    bool plain = p0.w > 0.0f && p1.w == p0.w && p2.w == p0.w &&\n";
    h += "                 !(p0.x == p1.x && p0.y == p1.y) && !(p0.x == p2.x && p0.y == p2.y) && !(p1.x == p2.x && p1.y == p2.y);\n";
    h += "    bool c0 = plain && ((p0.x == p1.x && p0.y == p2.y) || (p0.x == p2.x && p0.y == p1.y));\n";
    h += "    bool c1 = plain && !c0 && ((p1.x == p2.x && p1.y == p0.y) || (p1.x == p0.x && p1.y == p2.y));\n";
    h += "    bool c2 = plain && !c0 && !c1 && ((p2.x == p0.x && p2.y == p1.y) || (p2.x == p1.x && p2.y == p0.y));\n";
    h += "    V f, t3, t5, t6;\n";
    h += fourth + third + fifth + sixth;
    h += "    s.Append(v[0]);\n    s.Append(v[1]);\n    s.Append(t3);\n    s.RestartStrip();\n";
    h += "    s.Append(v[0]);\n    s.Append(t5);\n    s.Append(t6);\n";
    h += "}\n";
    return h;
}

}  // namespace lh::rectgs
