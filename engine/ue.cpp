#include "ue.h"

#include <windows.h>

#include <cstring>
#include <mutex>
#include <vector>

extern "C" {
#include "hde/hde64.h"  // MinHook's instruction length decoder
}
#include "log.h"
#include "safe_mem.h"

namespace pbz::ue {
namespace {

struct Section {
    Ptr start, end;
};
std::vector<Section> g_dataSections, g_codeSections;
Ptr g_moduleBase = 0, g_moduleEnd = 0;

struct LayoutInfo {
    bool ready = false;
    Ptr nameBlocks = 0;  // &FNamePool::Blocks[0]
    Ptr objArray = 0;    // &FChunkedFixedUObjectArray (when the chunk table is stored in plain form)
    int itemSize = 24;   // sizeof(FUObjectItem)
    int itemFlags = 8;   // offset of EInternalObjectFlags within FUObjectItem
    // Fallback when the chunk table can't be located: chunks found by scanning memory regions.
    static constexpr int kMaxChunks = 512;
    Ptr chunks[kMaxChunks]{};
    int numChunks = 0;
    // UObjectBase (stable across UE4.25-UE5.x shipping builds)
    int oFlags = 0x08, oIndex = 0x0C, oClass = 0x10, oName = 0x18, oOuter = 0x20;
    int ufNext = 0x28;  // UField::Next
    // UStruct (detected)
    int sSuper = -1, sChildProps = -1, sPropsSize = -1;
    // FField / FProperty (detected)
    int fClass = 0x08, fNext = -1, fName = -1, pOffset = -1;
    int fcName = -1;  // FFieldClass::Name (0 in older UE5, 0x30 in this build)
    Ptr structClass = 0;  // /Script/CoreUObject.Struct: the class of every UStruct (classes, structs)
    // UFunction / ProcessEvent (detected on first use; retried while the game is still loading)
    int probeAttempts = 0;
    DWORD nextProbe = 0;
    int funcFlags = -1, funcExec = -1;
    int peIndex = -1;  // UObject::ProcessEvent vtable slot
    int enumNames = -1;
    bool enumProbed = false;
} L;

// FProperty fields relative to Offset_Internal (FField is 0x30 bytes in UE5 shipping builds:
// ArrayDim, ElementSize, PropertyFlags, RepIndex, Offset_Internal, ..., then subclass data).
int PArrayDim() { return L.pOffset - 0x14; }
int PElementSize() { return L.pOffset - 0x10; }
int PFlags() { return L.pOffset - 0x0C; }
int PSubclass() { return L.pOffset + 0x2C; }

constexpr int kChunk = 64 * 1024;
constexpr uint32_t RF_ClassDefaultObject = 0x10, RF_ArchetypeObject = 0x20;
constexpr int32_t kInternalGarbage = 1 << 21;

#pragma pack(push, 1)
struct ObjHeader {
    Ptr vtable;
    uint32_t flags;
    int32_t index;
    Ptr cls;
    uint64_t name;
    Ptr outer;
};
#pragma pack(pop)
static_assert(sizeof(ObjHeader) == 0x28);

// Guarded read that yields T{} when the memory is unreadable. Even "permanent" engine data is
// read this way: Blueprint classes and their properties are created and freed during level
// loads, and a stale object hands us garbage pointers.
template <class T>
T D(Ptr a) {
    T v{};
    if (!GuardedCopy(&v, reinterpret_cast<const void*>(a), sizeof(T))) return T{};
    return v;
}

bool ReadHeader(Ptr obj, ObjHeader& h) { return IsUserPtr(obj) && SafeRead(obj, &h, sizeof(h)); }

// ------------------------------------------------------------------ names

bool NameEntry(uint32_t comparisonIndex, std::string& out) {
    uint32_t block = comparisonIndex >> 16;
    uint32_t offset = (comparisonIndex & 0xFFFF) * 2;
    if (!L.nameBlocks || block > D<uint32_t>(L.nameBlocks - 8)) return false;  // FNamePool::CurrentBlock
    Ptr base = D<Ptr>(L.nameBlocks + block * 8);
    if (!base) return false;
    Ptr e = base + offset;
    uint16_t header = D<uint16_t>(e);
    int len = header >> 6;
    if (len <= 0 || len > 1024) return false;
    if (header & 1) {  // wide entry
        char16_t w[1024];
        if (!SafeRead(e + 2, w, static_cast<size_t>(len) * 2)) return false;
        out.clear();
        for (int i = 0; i < len; ++i) out.push_back(w[i] < 128 ? static_cast<char>(w[i]) : '?');
    } else {
        char s[1024];
        if (!SafeRead(e + 2, s, static_cast<size_t>(len))) return false;
        out.assign(s, static_cast<size_t>(len));
    }
    return true;
}

std::string FieldName(Ptr field) { return FNameToString(D<uint64_t>(field + L.fName)); }

std::string FieldClassName(Ptr field) {
    Ptr fc = D<Ptr>(field + L.fClass);
    return fc && L.fcName >= 0 ? FNameToString(D<uint64_t>(fc + L.fcName)) : std::string();
}

bool EndsWith(const std::string& s, const char* suffix) {
    size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// ------------------------------------------------------------------ discovery

bool ReadModuleSections() {
    if (!g_dataSections.empty()) return true;
    g_moduleBase = reinterpret_cast<Ptr>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_moduleBase);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_moduleBase + dos->e_lfanew);
    g_moduleEnd = g_moduleBase + nt->OptionalHeader.SizeOfImage;
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        Ptr start = g_moduleBase + sec->VirtualAddress;
        if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) g_codeSections.push_back({start, start + sec->Misc.VirtualSize});
        if (!(sec->Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
        char name[9]{};
        memcpy(name, sec->Name, 8);
        g_dataSections.push_back({start, start + sec->Misc.VirtualSize});
        Log("Writable section %-8s %p size 0x%x", name, reinterpret_cast<void*>(start), sec->Misc.VirtualSize);
    }
    return !g_dataSections.empty();
}

bool FindNamePool() {
    for (const Section& s : g_dataSections) {
        for (Ptr a = s.start + 8; a + 8 <= s.end; a += 8) {
            Ptr v = D<Ptr>(a);
            if (!IsUserPtr(v) || (v >= g_moduleBase && v < g_moduleEnd)) continue;
            uint8_t buf[20];
            if (!SafeRead(v, buf, sizeof(buf))) continue;
            uint16_t h0, h1;
            memcpy(&h0, buf, 2);
            memcpy(&h1, buf + 6, 2);
            if ((h0 >> 6) != 4 || (h0 & 1) || memcmp(buf + 2, "None", 4) != 0) continue;
            if ((h1 >> 6) != 12 || memcmp(buf + 8, "ByteProperty", 12) != 0) continue;
            uint32_t currentBlock = D<uint32_t>(a - 8), cursor = D<uint32_t>(a - 4);
            if (currentBlock > 8191 || cursor > 0x20000) continue;
            L.nameBlocks = a;
            Log("FNamePool blocks at PBZ.exe+0x%llx (%u blocks)", static_cast<unsigned long long>(a - g_moduleBase),
                currentBlock + 1);
            return true;
        }
    }
    return false;
}

bool FindObjectArray() {
    for (const Section& s : g_dataSections) {
        for (Ptr a = s.start; a + 32 <= s.end; a += 8) {
            int32_t maxEl = D<int32_t>(a + 16), numEl = D<int32_t>(a + 20);
            int32_t maxCh = D<int32_t>(a + 24), numCh = D<int32_t>(a + 28);
            if (numEl < 0x1000 || numEl > maxEl || maxEl > 0x10000000) continue;
            if (numCh != (numEl + kChunk - 1) / kChunk || maxCh != (maxEl + kChunk - 1) / kChunk) continue;
            Ptr objects = D<Ptr>(a), prealloc = D<Ptr>(a + 8);
            if (!IsUserPtr(objects) || (prealloc && !IsUserPtr(prealloc))) continue;
            Ptr chunk0 = 0;
            if (!Read(objects, chunk0) || !IsUserPtr(chunk0)) continue;
            for (int size : {24, 16, 32}) {
                bool good = true;
                for (int i = 1; i <= 16 && good; ++i) {
                    Ptr obj = 0;
                    ObjHeader h;
                    good = Read(chunk0 + i * size, obj) && ReadHeader(obj, h) && h.index == i;
                }
                if (good) {
                    L.objArray = a;
                    L.itemSize = size;
                    Log("GUObjectArray at PBZ.exe+0x%llx: %d objects (max %d), item size %d",
                        static_cast<unsigned long long>(a - g_moduleBase), numEl, maxEl, size);
                    return true;
                }
            }
        }
    }
    return false;
}

// Each chunk is `new FUObjectItem[65536]`: a separate allocation that starts with the 16-byte
// array cookie {65536, 0}, followed by the items. Item 0 of chunk k holds the object whose
// InternalIndex is k*65536. This finds chunks without the (possibly obfuscated) chunk table.
bool ChunkStartsAt(Ptr base, int& chunkIndex, int& itemSize) {
    uint64_t cookie[2];
    // cookie[1] is padding and may hold stale bits, so only the element count is checked.
    if (!SafeRead(base, cookie, sizeof(cookie)) || cookie[0] != static_cast<uint64_t>(kChunk)) return false;
    Ptr items = base + 16;
    for (int size : {24, 16, 32}) {
        Ptr o0 = 0, o1 = 0;
        ObjHeader h0, h1;
        if (!Read(items, o0) || !Read(items + size, o1) || !ReadHeader(o0, h0) || !ReadHeader(o1, h1)) continue;
        if (h0.index % kChunk != 0 || h1.index != h0.index + 1) continue;
        chunkIndex = h0.index / kChunk;
        itemSize = size;
        return true;
    }
    return false;
}

bool ScanObjectChunks() {
    Ptr found[LayoutInfo::kMaxChunks]{};
    int foundSize = 0;
    MEMORY_BASIC_INFORMATION mbi;
    const SIZE_T minSize = 16 + static_cast<SIZE_T>(kChunk) * 16;
    for (Ptr a = 0x10000; a < 0x7FFFFFFF0000ull && VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi));
         a = reinterpret_cast<Ptr>(mbi.BaseAddress) + mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.RegionSize < minSize) continue;
        if (mbi.BaseAddress != mbi.AllocationBase) continue;
        int k = -1, size = 0;
        Ptr base = reinterpret_cast<Ptr>(mbi.BaseAddress);
        if (!ChunkStartsAt(base, k, size) || k >= LayoutInfo::kMaxChunks) continue;
        if (foundSize && size != foundSize) continue;
        foundSize = size;
        found[k] = base + 16;
    }
    int n = 0;
    while (n < LayoutInfo::kMaxChunks && found[n]) ++n;
    if (n == 0) return false;
    // Determine where EInternalObjectFlags lives: object 0 (/Script/CoreUObject) is RootSet (1<<30).
    int flagsOff = -1;
    for (int off = 8; off + 4 <= foundSize && flagsOff < 0; off += 4) {
        uint32_t v = 0;
        if (Read(found[0] + off, v) && (v & (1u << 30)) && (v & 0xFFFF) == 0) flagsOff = off;
    }
    for (int i = 0; i < n; ++i) L.chunks[i] = found[i];
    L.numChunks = n;
    L.itemSize = foundSize;
    if (flagsOff >= 0) L.itemFlags = flagsOff;
    return true;
}

// Called when a lookup goes past the known chunks: the array may have grown.
void RefreshChunksIfGrown() {
    static DWORD last = 0;
    if (L.objArray || GetTickCount() - last < 5000) return;
    last = GetTickCount();
    int before = L.numChunks;
    ScanObjectChunks();
    if (L.numChunks != before) Log("Object array grew: %d chunks", L.numChunks);
}

// An FField's FFieldClass carries a name like "DoubleProperty"; where that name sits inside
// FFieldClass differs between engine versions. Returns the offset at which `field`'s class is
// named exactly one of `typeNames`, or -1.
int FieldClassNameOffset(Ptr field, std::initializer_list<const char*> typeNames) {
    Ptr fieldClass = 0;
    if (!IsUserPtr(field) || !Read(field + L.fClass, fieldClass) || !IsUserPtr(fieldClass)) return -1;
    for (int off = 0; off <= 0x48; off += 8) {
        uint64_t name = 0;
        if (!Read(fieldClass + off, name)) continue;
        std::string s = FNameToString(name);
        for (const char* t : typeNames)
            if (s == t) return off;
    }
    return -1;
}

// Only valid once the layout is known: FFieldClass::Name is found from FVector's own fields,
// never guessed from an arbitrary pointer (a wrong guess made during startup used to stick and
// fail every later attempt).
bool LooksLikeField(Ptr f) {
    Ptr fieldClass = 0;
    uint64_t name = 0;
    return L.fcName >= 0 && IsUserPtr(f) && Read(f + L.fClass, fieldClass) && IsUserPtr(fieldClass) &&
           Read(fieldClass + L.fcName, name) && EndsWith(FNameToString(name), "Property");
}

// Logged once if detection keeps failing: what sits at each candidate ChildProperties offset.
void LogVectorCandidates(Ptr vectorStruct) {
    static bool logged = false;
    if (logged) return;
    logged = true;
    for (int off = 0x30; off <= 0xA0; off += 8) {
        Ptr p = D<Ptr>(vectorStruct + off);
        Ptr fieldClass = IsUserPtr(p) ? D<Ptr>(p + L.fClass) : 0;
        std::string names;
        for (int o = 0; IsUserPtr(fieldClass) && o <= 0x48; o += 8) {
            std::string s = FNameToString(D<uint64_t>(fieldClass + o));
            if (!s.empty()) names += " +" + std::to_string(o) + "=" + s;
        }
        Log("  Vector+0x%02x = %p%s", off, reinterpret_cast<void*>(p), names.c_str());
    }
}

// Everything is worked out into locals and stored only when the whole layout checks out, so a
// failed attempt (the game still starting) leaves nothing half-detected behind.
bool DetectStructLayout() {
    static int failures = 0;
    std::vector<Ptr> found(4, 0);
    const char* paths[4] = {"/Script/CoreUObject.Object", "/Script/Engine.Actor", "/Script/Engine.Pawn",
                            "/Script/CoreUObject.Vector"};
    for (int i = 0; i < 4; ++i) {
        found[i] = FindObjectByPath(paths[i]);
        if (!found[i]) {
            Log("Layout detection: %s not found yet", paths[i]);
            return false;
        }
    }
    Ptr objectCls = found[0], actorCls = found[1], pawnCls = found[2], vectorStruct = found[3];

    int super = -1;
    for (int off = 0x28; off <= 0x80; off += 8) {
        if (D<Ptr>(pawnCls + off) == actorCls && D<Ptr>(actorCls + off) == objectCls) {
            super = off;
            break;
        }
    }
    if (super < 0) {
        Log("Layout detection: UStruct::SuperStruct not found");
        return false;
    }

    // ChildProperties, FField::Name/Next and FFieldClass::Name from FVector { X, Y, Z }: the first
    // field and the one after it must both be named X, Y or Z and be Double/FloatProperties.
    const auto components = {"DoubleProperty", "FloatProperty"};
    int childProps = -1, nameOff = -1, nextOff = -1, classNameOff = -1;
    for (int off = 0x30; off <= 0xA0 && childProps < 0; off += 8) {
        Ptr first = D<Ptr>(vectorStruct + off);
        int fc = FieldClassNameOffset(first, components);
        if (fc < 0) continue;
        for (int no : {0x28, 0x20, 0x30, 0x18}) {
            std::string s = FNameToString(D<uint64_t>(first + no));
            if (s != "X" && s != "Y" && s != "Z") continue;
            for (int nx : {0x20, 0x18, 0x28, 0x10}) {
                if (nx == no) continue;
                Ptr second = D<Ptr>(first + nx);
                if (FieldClassNameOffset(second, components) != fc) continue;
                std::string s2 = FNameToString(D<uint64_t>(second + no));
                if ((s2 == "X" || s2 == "Y" || s2 == "Z") && s2 != s) {
                    childProps = off;
                    nameOff = no;
                    nextOff = nx;
                    classNameOff = fc;
                    break;
                }
            }
            if (childProps >= 0) break;
        }
    }
    if (childProps < 0) {
        Log("Layout detection: ChildProperties/FField layout not found");
        if (++failures == 5) LogVectorCandidates(vectorStruct);
        return false;
    }

    // FProperty::Offset_Internal: X=0, Y=s, Z=2s (s = 8 for UE5 double vectors, 4 for float).
    Ptr fields[3]{};
    int n = 0;
    for (Ptr f = D<Ptr>(vectorStruct + childProps); f && n < 3; f = D<Ptr>(f + nextOff)) fields[n++] = f;
    if (n < 3) return false;
    int propOffset = -1;
    for (int po = 0x30; po <= 0x80 && propOffset < 0; po += 4) {
        int32_t x = -1, y = -1, z = -1;
        for (int i = 0; i < 3; ++i) {
            int32_t v = D<int32_t>(fields[i] + po);
            std::string name = FNameToString(D<uint64_t>(fields[i] + nameOff));
            if (name == "X") x = v;
            if (name == "Y") y = v;
            if (name == "Z") z = v;
        }
        if (x == 0 && (y == 4 || y == 8) && z == 2 * y) propOffset = po;
    }
    if (propOffset < 0) {
        Log("Layout detection: FProperty::Offset_Internal not found");
        return false;
    }
    // UStruct::PropertiesSize: FVector is 0x18 bytes, FQuat 0x20, FTransform 0x60.
    Ptr quat = FindObjectByPath("/Script/CoreUObject.Quat"), transform = FindObjectByPath("/Script/CoreUObject.Transform");
    int propsSize = -1;
    for (int off = childProps + 8; off <= 0xF8 && propsSize < 0; off += 4) {
        if (D<int32_t>(vectorStruct + off) == 0x18 && (!quat || D<int32_t>(quat + off) == 0x20) &&
            (!transform || D<int32_t>(transform + off) == 0x60))
            propsSize = off;
    }

    L.sSuper = super;
    L.sChildProps = childProps;
    L.sPropsSize = propsSize;
    L.fName = nameOff;
    L.fNext = nextOff;
    L.fcName = classNameOff;
    L.pOffset = propOffset;
    int32_t elementSize = D<int32_t>(fields[0] + PElementSize()), arrayDim = D<int32_t>(fields[0] + PArrayDim());
    Log("Layout: SuperStruct=0x%x ChildProperties=0x%x PropertiesSize=0x%x FField.Next=0x%x FField.Name=0x%x "
        "FFieldClass.Name=0x%x FProperty.Offset=0x%x (Vector.X: ElementSize %d, ArrayDim %d)",
        L.sSuper, L.sChildProps, L.sPropsSize, L.fNext, L.fName, L.fcName, L.pOffset, elementSize, arrayDim);
    return true;
}

Ptr ItemAt(int32_t index) {
    if (index < 0) return 0;
    if (index >= ObjectCount()) {
        RefreshChunksIfGrown();
        if (index >= ObjectCount()) return 0;
    }
    Ptr chunk = L.objArray ? D<Ptr>(D<Ptr>(L.objArray) + static_cast<Ptr>(index / kChunk) * 8)
                           : L.chunks[index / kChunk];
    return chunk ? chunk + static_cast<Ptr>(index % kChunk) * L.itemSize : 0;
}

void FillPropInfo(Ptr f, PropInfo& info) {
    info.field = f;
    info.offset = D<int32_t>(f + L.pOffset);
    info.elementSize = D<int32_t>(f + PElementSize());
    info.arrayDim = D<int32_t>(f + PArrayDim());
    info.flags = D<uint64_t>(f + PFlags());
    info.nameIndex = D<uint32_t>(f + L.fName);
    info.type = FieldClassName(f);
    Ptr sub = f + PSubclass();
    const std::string& t = info.type;
    if (t == "BoolProperty") {
        uint8_t b[4]{};
        SafeRead(sub, b, 4);  // FieldSize, ByteOffset, ByteMask, FieldMask
        info.boolByteOffset = b[1];
        info.boolByteMask = b[2];
        info.boolFieldMask = b[3];
    } else if (t == "ArrayProperty") {
        // Some engine versions put an EArrayPropertyFlags byte before Inner.
        Ptr inner = D<Ptr>(sub);
        info.inner = LooksLikeField(inner) ? inner : D<Ptr>(sub + 8);
    } else if (t == "StructProperty" || t == "ObjectProperty" || t == "WeakObjectProperty" ||
               t == "LazyObjectProperty" || t == "SoftObjectProperty" || t == "InterfaceProperty" ||
               t == "ByteProperty" || t == "SetProperty" || t == "DelegateProperty" ||
               t == "MulticastInlineDelegateProperty" || t == "MulticastSparseDelegateProperty") {
        info.inner = D<Ptr>(sub);
    } else if (t == "ClassProperty" || t == "SoftClassProperty" || t == "MapProperty" || t == "EnumProperty") {
        info.inner = D<Ptr>(sub);
        info.inner2 = D<Ptr>(sub + 8);
    }
}

// ------------------------------------------------------------------ functions / ProcessEvent

bool FindBytes(const uint8_t* hay, size_t n, const uint8_t* pat, const bool* any, size_t m) {
    for (size_t i = 0; i + m <= n; ++i) {
        size_t j = 0;
        while (j < m && (any[j] || hay[i + j] == pat[j])) ++j;
        if (j == m) return true;
    }
    return false;
}

// test dword ptr [reg+FunctionFlags], imm32 with the given flag value.
bool HasFlagTest(const uint8_t* code, size_t n, uint32_t flag) {
    uint8_t pat[10] = {0xF7, 0};
    bool any[10] = {false, true};
    uint32_t off = static_cast<uint32_t>(L.funcFlags);
    memcpy(pat + 2, &off, 4);
    memcpy(pat + 6, &flag, 4);
    for (int i = 2; i < 10; ++i) any[i] = false;
    return FindBytes(code, n, pat, any, sizeof(pat));
}

std::mutex g_probeMutex;

// Finds UFunction::Func and UFunction::FunctionFlags from a few well-known native engine
// functions, then UObject::ProcessEvent's vtable slot. The engine's objects are still being
// created when reflection first becomes ready, so a failed probe is retried for two minutes.
void ProbeFunctions() {
    if (L.peIndex >= 0 || !L.ready || L.probeAttempts >= 12) return;
    std::lock_guard<std::mutex> lock(g_probeMutex);
    if (L.peIndex >= 0 || L.probeAttempts >= 12 || static_cast<int32_t>(GetTickCount() - L.nextProbe) < 0) return;
    ++L.probeAttempts;
    L.nextProbe = GetTickCount() + 10000;

    Ptr pc = FindObjectByPath("/Script/Engine.PlayerController"), actor = FindObjectByPath("/Script/Engine.Actor");
    Ptr funcs[5] = {FindFunction(pc, "WasInputKeyJustPressed"), FindFunction(pc, "ToggleSpeaking"),
                    FindFunction(pc, "SwitchLevel"), FindFunction(actor, "K2_TeleportTo"),
                    FindFunction(actor, "K2_GetActorLocation")};
    for (Ptr f : funcs) {
        if (!f) {
            Log("UFunction probe: engine functions not loaded yet (attempt %d)", L.probeAttempts);
            return;
        }
    }
    // Func: the first slot that holds a code pointer in every one of them.
    for (int off = 0x90; off <= 0x140 && L.funcExec < 0; off += 8) {
        bool all = true;
        for (Ptr f : funcs) all = all && IsGameCode(D<Ptr>(f + off));
        if (all) L.funcExec = off;
    }
    // FunctionFlags: FUNC_Native and an access flag on all of them, FUNC_BlueprintCallable on
    // K2_TeleportTo. Normally 0x28 bytes before Func; other nearby slots are tried after it.
    for (int i = 0; L.funcExec >= 0 && i <= 16 && L.funcFlags < 0; ++i) {
        int off = i == 0 ? L.funcExec - 0x28 : L.funcExec - 4 * i;
        if (i > 0 && off == L.funcExec - 0x28) continue;
        bool all = (D<uint32_t>(funcs[3] + off) & 0x04000000) != 0;
        for (Ptr f : funcs) {
            uint32_t v = D<uint32_t>(f + off);
            all = all && (v & 0x400) && (v & 0x000E0000);
        }
        if (all) L.funcFlags = off;
    }
    if (L.funcFlags < 0) {
        Log("UFunction probe: FunctionFlags not found (Func at 0x%x); game functions can't be called", L.funcExec);
        L.probeAttempts = 12;
        return;
    }
    // UObject::ProcessEvent is the virtual that tests FUNC_Native (0x400) and FUNC_HasOutParms
    // (0x400000) on the function it is given (the method Dumper-7 uses).
    Ptr cdo = FindObjectByPath("/Script/CoreUObject.Default__Object");
    Ptr vtable = cdo ? D<Ptr>(cdo) : 0;
    static uint8_t code[0x1000];
    for (int i = 0; vtable && i < 0x100 && L.peIndex < 0; ++i) {
        Ptr fn = D<Ptr>(vtable + static_cast<Ptr>(i) * 8);
        if (!IsGameCode(fn)) continue;
        size_t got = 0;
        while (got < sizeof(code) && SafeRead(fn + got, code + got, 0x100)) got += 0x100;
        if (got < 0x400) continue;
        if (HasFlagTest(code, 0x400, 0x400) && HasFlagTest(code, got, 0x400000)) L.peIndex = i;
    }
    if (L.peIndex < 0) L.probeAttempts = 12;  // the layout is known; searching again won't help
    Log("UFunction layout: FunctionFlags=0x%x Func=0x%x; ProcessEvent vtable slot %d", L.funcFlags, L.funcExec,
        L.peIndex);
}

}  // namespace

// ------------------------------------------------------------------ public API

bool IsUserPtr(Ptr p) { return p >= 0x10000 && p < 0x7FFFFFFF0000ull && (p & 7) == 0; }

bool IsGameCode(Ptr p) {
    for (const Section& s : g_codeSections)
        if (p >= s.start && p < s.end) return true;
    return false;
}

bool SafeRead(Ptr address, void* out, size_t size) {
    return address && GuardedCopy(out, reinterpret_cast<const void*>(address), size);
}

std::string FNameToString(uint64_t fname) {
    uint32_t index = static_cast<uint32_t>(fname);
    uint32_t number = static_cast<uint32_t>(fname >> 32);
    std::string s;
    if (!NameEntry(index, s)) return {};
    if (number > 0) s += "_" + std::to_string(number - 1);
    return s;
}

bool IsReady() { return L.ready; }

bool Initialize() {
    if (L.ready) return true;
    if (!ReadModuleSections()) return false;
    if (!L.nameBlocks && !FindNamePool()) {
        Log("FNamePool not found yet");
        return false;
    }
    if (!L.objArray && !L.numChunks && !FindObjectArray()) {
        if (!ScanObjectChunks()) {
            Log("GUObjectArray not found yet");
            return false;
        }
        Log("GUObjectArray chunk table not found; using %d chunks found in memory (item size %d, flags at +0x%x)",
            L.numChunks, L.itemSize, L.itemFlags);
    }
    if (L.sChildProps < 0 && !DetectStructLayout()) return false;
    if (!L.structClass) {
        L.structClass = FindObjectByPath("/Script/CoreUObject.Struct");
        if (!L.structClass) {
            Log("Layout detection: /Script/CoreUObject.Struct not found yet");
            return false;
        }
    }
    L.ready = true;
    ProbeFunctions();
    return true;
}

int32_t ObjectCount() {
    if (L.objArray) return D<int32_t>(L.objArray + 20);
    return L.numChunks * kChunk;  // unused slots are null and skipped by callers
}

Ptr ObjectAt(int32_t index) {
    Ptr item = ItemAt(index);
    return item ? D<Ptr>(item) : 0;
}

Ptr ClassOf(Ptr object) {
    ObjHeader h;
    return ReadHeader(object, h) ? h.cls : 0;
}

Ptr OuterOf(Ptr object) {
    ObjHeader h;
    return ReadHeader(object, h) ? h.outer : 0;
}

Ptr SuperOf(Ptr structOrClass) { return L.sSuper >= 0 && IsUserPtr(structOrClass) ? D<Ptr>(structOrClass + L.sSuper) : 0; }

std::string NameOf(Ptr object) {
    ObjHeader h;
    return ReadHeader(object, h) ? FNameToString(h.name) : std::string();
}

std::string PathOf(Ptr object) {
    std::string path;
    ObjHeader h;
    for (int depth = 0; depth < 32 && ReadHeader(object, h); ++depth) {
        std::string name = FNameToString(h.name);
        path = path.empty() ? name : name + "." + path;
        object = h.outer;
    }
    return path;
}

bool IsDefaultObject(Ptr object) {
    ObjHeader h;
    return !ReadHeader(object, h) || (h.flags & (RF_ClassDefaultObject | RF_ArchetypeObject));
}

bool IsAlive(Ptr object, Ptr expectedClass) {
    ObjHeader h;
    if (!ReadHeader(object, h)) return false;
    // A freed object's memory can be reused by a new object at the same address; the class
    // check keeps us from writing a float into some unrelated object.
    if (expectedClass && h.cls != expectedClass) return false;
    Ptr item = ItemAt(h.index);
    return item && D<Ptr>(item) == object && !(D<int32_t>(item + L.itemFlags) & kInternalGarbage);
}

bool GetInfo(Ptr object, ObjectInfo& out) {
    ObjHeader h;
    if (!ReadHeader(object, h)) return false;
    out.cls = h.cls;
    out.outer = h.outer;
    out.name = h.name;
    out.flags = h.flags;
    out.index = h.index;
    out.isDefault = (h.flags & (RF_ClassDefaultObject | RF_ArchetypeObject)) != 0;
    return true;
}

bool IsChildOf(Ptr cls, Ptr baseClass) {
    if (!baseClass || L.sSuper < 0) return false;
    for (int depth = 0; IsUserPtr(cls) && depth < 64; ++depth) {
        if (cls == baseClass) return true;
        cls = D<Ptr>(cls + L.sSuper);
    }
    return false;
}

bool IsA(Ptr object, Ptr baseClass) { return IsChildOf(ClassOf(object), baseClass); }

bool IsStruct(Ptr object) { return IsA(object, L.structClass); }

void ForEachObject(const std::function<bool(int32_t, Ptr)>& fn) {
    RefreshChunksIfGrown();
    int32_t count = ObjectCount();
    for (int32_t i = 0; i < count; ++i) {
        Ptr obj = ObjectAt(i);
        if (obj && !fn(i, obj)) return;
    }
}

Ptr FindObjectByPath(const std::string& path) {
    size_t dot = path.find_last_of('.');
    std::string leaf = dot == std::string::npos ? path : path.substr(dot + 1);
    Ptr result = 0;
    ForEachObject([&](int32_t, Ptr obj) {
        if (NameOf(obj) == leaf && PathOf(obj) == path) {
            result = obj;
            return false;
        }
        return true;
    });
    return result;
}

Ptr FindClassByName(const std::string& shortName) {
    Ptr result = 0;
    ForEachObject([&](int32_t, Ptr obj) {
        // Name first (cheap); then make sure it really is a UStruct. A class-name suffix test
        // is not enough: e.g. USoundClass objects have a "...Class" metaclass but no properties.
        if (NameOf(obj) != shortName || !IsStruct(obj)) return true;
        result = obj;
        return false;
    });
    return result;
}

void ForEachProperty(Ptr structOrClass, const std::function<void(const std::string&, const PropInfo&)>& fn) {
    if (!IsUserPtr(structOrClass) || L.sChildProps < 0) return;
    int guard = 0;
    for (Ptr f = D<Ptr>(structOrClass + L.sChildProps); IsUserPtr(f) && guard < 4096;
         f = D<Ptr>(f + L.fNext), ++guard) {
        PropInfo info;
        FillPropInfo(f, info);
        fn(FieldName(f), info);
    }
}

PropInfo FindProperty(Ptr structOrClass, const std::string& name) {
    PropInfo result;
    for (int depth = 0; structOrClass && depth < 64 && !result; ++depth) {
        ForEachProperty(structOrClass, [&](const std::string& n, const PropInfo& p) {
            if (!result && n == name) result = p;
        });
        structOrClass = D<Ptr>(structOrClass + L.sSuper);
    }
    return result;
}

std::string PropertyTypeName(Ptr field) {
    if (!IsUserPtr(field)) return "?";
    PropInfo p;
    FillPropInfo(field, p);
    const std::string& t = p.type;
    auto named = [&](const std::string& kind, Ptr obj) { return kind + "<" + (obj ? NameOf(obj) : "?") + ">"; };
    if (t == "StructProperty") return named("Struct", p.inner);
    if (t == "ObjectProperty") return named("Object", p.inner);
    if (t == "WeakObjectProperty") return named("WeakObject", p.inner);
    if (t == "SoftObjectProperty") return named("SoftObject", p.inner);
    if (t == "ClassProperty") return named("Class", p.inner2);
    if (t == "ByteProperty" && p.inner) return named("Byte", p.inner);
    if (t == "EnumProperty") return named("Enum", p.inner2);
    if (t == "ArrayProperty") return "Array<" + PropertyTypeName(p.inner) + ">";
    if (t == "SetProperty") return "Set<" + PropertyTypeName(p.inner) + ">";
    if (t == "MapProperty") return "Map<" + PropertyTypeName(p.inner) + ", " + PropertyTypeName(p.inner2) + ">";
    if (t == "BoolProperty" && p.boolFieldMask != 0xFF) {
        char buf[48];
        snprintf(buf, sizeof(buf), "Bool(bit 0x%02x)", p.boolByteMask);
        return buf;
    }
    if (EndsWith(t, "Property")) return t.substr(0, t.size() - 8);
    return t;
}

int32_t StructSize(Ptr structOrClass) {
    return L.sPropsSize >= 0 && IsUserPtr(structOrClass) ? D<int32_t>(structOrClass + L.sPropsSize) : 0;
}

void ForEachFunction(Ptr cls, const std::function<void(Ptr)>& fn) {
    if (!IsUserPtr(cls) || L.sSuper < 0) return;
    int guard = 0;
    // UStruct::Children (UField list) follows SuperStruct.
    for (Ptr f = D<Ptr>(cls + L.sSuper + 8); IsUserPtr(f) && guard < 8192; f = D<Ptr>(f + L.ufNext), ++guard)
        fn(f);
}

Ptr FindFunction(Ptr cls, const std::string& name) {
    for (int depth = 0; IsUserPtr(cls) && depth < 64; ++depth) {
        Ptr found = 0;
        ForEachFunction(cls, [&](Ptr f) {
            if (!found && NameOf(f) == name) found = f;
        });
        if (found) return found;
        cls = D<Ptr>(cls + L.sSuper);
    }
    return 0;
}

uint32_t FunctionFlags(Ptr function) {
    ProbeFunctions();
    return L.funcFlags >= 0 && IsUserPtr(function) ? D<uint32_t>(function + L.funcFlags) : 0;
}

Ptr FunctionExec(Ptr function) {
    ProbeFunctions();
    if (L.funcExec < 0 || !IsUserPtr(function)) return 0;
    Ptr exec = D<Ptr>(function + L.funcExec);
    return IsGameCode(exec) ? exec : 0;
}

// The exec thunk unpacks the parameters from the script frame, advances the frame's code
// pointer past them (P_FINISH: a store to FFrame::Code at +0x20), then calls the C++ function.
Ptr FunctionImpl(Ptr function) {
    Ptr thunk = FunctionExec(function);
    for (int hop = 0; thunk && hop < 3; ++hop) {
        uint8_t buf[0x400 + 16]{};
        if (!SafeRead(thunk, buf, 0x400)) return 0;
        bool finished = false;
        bool followed = false;
        for (size_t pos = 0; pos < 0x400;) {
            hde64s hs;
            unsigned len = hde64_disasm(buf + pos, &hs);
            if (!len || (hs.flags & F_ERROR)) return 0;
            uint8_t op = hs.opcode;
            if (pos == 0 && op == 0xE9) {  // jump thunk: follow it
                thunk = thunk + 5 + static_cast<int32_t>(hs.imm.imm32);
                followed = true;
                break;
            }
            bool storesCode = hs.rex_w && (op == 0x89 || op == 0x01) && hs.modrm_mod == 1 && hs.modrm_rm != 4 &&
                              hs.disp.disp8 == 0x20;
            if (storesCode) finished = true;
            else if (finished && op == 0xE8) return thunk + pos + len + static_cast<int32_t>(hs.imm.imm32);
            if (op == 0xC3 || op == 0xCC) return 0;
            pos += len;
        }
        if (!followed) return 0;
    }
    return 0;
}

bool CanCallFunctions() {
    ProbeFunctions();
    return L.peIndex >= 0;
}

bool CallFunction(Ptr object, Ptr function, void* params) {
    if (!CanCallFunctions() || !IsUserPtr(object) || !IsUserPtr(function)) return false;
    Ptr vtable = D<Ptr>(object);
    Ptr fn = vtable ? D<Ptr>(vtable + static_cast<Ptr>(L.peIndex) * 8) : 0;
    if (!IsGameCode(fn)) return false;
    reinterpret_cast<void (*)(Ptr, Ptr, void*)>(fn)(object, function, params);
    return true;
}

void ForEachEnumValue(Ptr uenum, const std::function<void(const std::string&, int64_t)>& fn) {
    if (!L.enumProbed) {
        L.enumProbed = true;
        Ptr probe = FindObjectByPath("/Script/Engine.EMovementMode");
        for (int off = 0x30; probe && off <= 0x60 && L.enumNames < 0; off += 8) {
            Ptr data = D<Ptr>(probe + off);
            int32_t num = D<int32_t>(probe + off + 8);
            if (!IsUserPtr(data) || num < 2 || num > 64) continue;
            if (FNameToString(D<uint64_t>(data)).find("MOVE_None") != std::string::npos) L.enumNames = off;
        }
    }
    if (L.enumNames < 0 || !IsUserPtr(uenum)) return;
    Ptr data = D<Ptr>(uenum + L.enumNames);
    int32_t num = D<int32_t>(uenum + L.enumNames + 8);
    if (!IsUserPtr(data) || num < 0 || num > 4096) return;
    for (int32_t i = 0; i < num; ++i)
        fn(FNameToString(D<uint64_t>(data + static_cast<Ptr>(i) * 16)), D<int64_t>(data + static_cast<Ptr>(i) * 16 + 8));
}

}  // namespace pbz::ue
