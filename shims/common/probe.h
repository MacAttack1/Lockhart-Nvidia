// probe.h - "probe" COM objects for Xbox interfaces Lockhart doesn't implement yet.
//
// A probe is a stand-in object with a 512-entry vtable. When the game calls a method on it,
// Lockhart logs the interface name, the method's vtable index, the first three arguments and
// the caller, then stops the game (or returns 0 with LH_CONTINUE=1). That tells us exactly
// which methods to implement next, in the order the game needs them.
//
// Built-in behaviour: #0 QueryInterface logs the requested IID and returns E_NOINTERFACE;
// #1 AddRef / #2 Release return 1 silently. Rules can make further methods return a fixed
// value (logged once) so the game can get past methods whose effect doesn't matter yet.
//
// The object reserves 0xC00 zeroed bytes after the vtable pointer: Xbox graphics objects
// (IGraphicsUnknown) keep their reference count inline and the game updates it directly, and
// the game's inlined command-list code keeps state there.
#pragma once
#include <cstddef>
#include <cstdint>

namespace lh {

struct ProbeRule {
    int index;          // vtable slot
    uint64_t result;    // value returned in RAX
    const char* note;   // what we believe the method is (for the log)
};

void* make_probe(const char* interface_name, const ProbeRule* rules = nullptr, int rule_count = 0);

// Partly implemented interfaces: start from a fresh copy of the probe vtable (every slot logs and
// stops), overwrite the slots you implement, and create objects that carry `extra_bytes` of your
// own state (reachable with probe_data). Slots 0-2 still behave as described above unless replaced.
constexpr int kProbeSlots = 512;
void** probe_vtable_copy();
void* make_probe_object(const char* interface_name, void** vtable, std::size_t extra_bytes);
void* probe_data(void* object);
// True if `p` is one of our objects (any pointer may be asked, even an invalid one).
bool is_probe(const void* p);

}  // namespace lh
