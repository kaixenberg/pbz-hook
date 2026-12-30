#pragma once
// Minimal Unreal Engine 5 reflection, discovered at runtime:
//   * FNamePool        -> name strings
//   * FUObjectArray    -> every UObject
//   * UStruct / FField -> class hierarchy, property offsets and types by name
//   * UFunction        -> native implementations, and calls through UObject::ProcessEvent
// Layout offsets that vary between engine builds are detected, not hard-coded.
#include <cstdint>
#include <functional>
#include <string>

namespace pbz::ue {

using Ptr = uintptr_t;

struct PropInfo {
    int32_t offset = -1;
    int32_t elementSize = 0;
    int32_t arrayDim = 1;
    uint32_t nameIndex = 0;  // FName comparison index of the property name
    uint64_t flags = 0;      // EPropertyFlags
    Ptr field = 0;           // FProperty*
    Ptr inner = 0;           // see PBZPropInfo in pbz_sdk.h
    Ptr inner2 = 0;
    uint8_t boolByteOffset = 0, boolByteMask = 0, boolFieldMask = 0;
    std::string type;        // FFieldClass name, e.g. "FloatProperty", "StructProperty"
    explicit operator bool() const { return offset >= 0; }
};

// One-time discovery. Returns false until the game has finished starting up; call again later.
bool Initialize();
bool IsReady();

// Safe memory access (returns false instead of crashing on a bad address). Every read of game
// memory goes through this: objects can be freed while we read them.
bool SafeRead(Ptr address, void* out, size_t size);
template <class T>
bool Read(Ptr address, T& out) {
    return SafeRead(address, &out, sizeof(T));
}
bool IsUserPtr(Ptr p);
bool IsGameCode(Ptr p);  // inside PBZ.exe's image and executable

// Objects
struct ObjectInfo {
    Ptr cls = 0;
    Ptr outer = 0;
    uint64_t name = 0;
    uint32_t flags = 0;
    int32_t index = -1;
    bool isDefault = false;  // CDO or archetype
};
bool GetInfo(Ptr object, ObjectInfo& out);  // one safe read of the object header
bool IsChildOf(Ptr cls, Ptr baseClass);     // walks SuperStruct (class metadata is permanent)
int32_t ObjectCount();
Ptr ObjectAt(int32_t index);
Ptr ClassOf(Ptr object);
Ptr OuterOf(Ptr object);
Ptr SuperOf(Ptr structOrClass);
std::string FNameToString(uint64_t fname);
std::string NameOf(Ptr object);
std::string PathOf(Ptr object);  // "/Script/Engine.PlayerController"
bool IsDefaultObject(Ptr object);  // CDOs and archetypes
// Still registered in the object array and not garbage; with expectedClass, also still that
// exact class (a freed object's address can be reused by a new, unrelated object).
bool IsAlive(Ptr object, Ptr expectedClass = 0);
bool IsA(Ptr object, Ptr baseClass);
bool IsStruct(Ptr object);  // a UStruct (class, script struct, function): only these have properties

// Classes and properties
Ptr FindObjectByPath(const std::string& path);
Ptr FindClassByName(const std::string& shortName);  // first class/struct with that name
PropInfo FindProperty(Ptr structOrClass, const std::string& name);  // searches super classes too
void ForEachProperty(Ptr structOrClass, const std::function<void(const std::string& name, const PropInfo&)>& fn);
void ForEachObject(const std::function<bool(int32_t index, Ptr object)>& fn);  // return false to stop
std::string PropertyTypeName(Ptr field);  // "ArrayProperty<ObjectProperty<Actor>>"
int32_t StructSize(Ptr structOrClass);    // UStruct::PropertiesSize

// Functions
Ptr FindFunction(Ptr cls, const std::string& name);  // searches super classes too
void ForEachFunction(Ptr cls, const std::function<void(Ptr function)>& fn);  // this class only
uint32_t FunctionFlags(Ptr function);
Ptr FunctionExec(Ptr function);  // UFunction::Func (native exec thunk)
Ptr FunctionImpl(Ptr function);  // C++ implementation the exec thunk calls (0 if not found)
bool CanCallFunctions();         // UObject::ProcessEvent located
bool CallFunction(Ptr object, Ptr function, void* params);  // game thread only

// UEnum names, for the SDK dump.
void ForEachEnumValue(Ptr uenum, const std::function<void(const std::string& name, int64_t value)>& fn);

}  // namespace pbz::ue
