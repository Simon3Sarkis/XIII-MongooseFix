module;

#include <common.hxx>

export module weaponspread;

import common;
import settings;
import logging;

// Bullet spread. Every instant-hit weapon fires within a cone of TraceAccuracy percent of its range.
// Script ramps fVarAccuracy by TraceAccuracy/5 per shot of sustained fire up to TraceAccuracy, and
// lets it settle back to TraceAccuracy/3 when idle. The Kalashnikov's 9 against the M16's 6 is why it
// sprays so much past close range.
//
// TraceAccuracy is a per-instance property, and enemies carry their own weapon instances. So once a
// frame the player's weapon (and its dual-wield slave) is set to its class default times the
// setting: enemies keep stock accuracy, and the scaled value never compounds through savegames or
// level travel since it is always taken from the class default.
//
// Offsets come from the engine's own property objects (AWeapon, APawn and AController are native), and
// are checked against each other before anything is written.

using StaticFindObject_t = void* (__cdecl*)(void* pClass, void* pOuter, const char* szName, int bExactClass);
using StaticClass_t = void* (__cdecl*)();
using GetDefaultObject_t = void* (__fastcall*)(void* pClass, void*);
using IsA_t = int(__fastcall*)(const void* pObject, void*, void* pClass);

static constexpr auto nOffsetClass = 0x24;
static int nOffsetPropertyOffset = 0;                // UProperty::Offset, found in Init
static void* const pAnyPackage = reinterpret_cast<void*>(-1);

static GetDefaultObject_t pGetDefaultObject = nullptr;
static IsA_t pIsA = nullptr;
static const char* (__thiscall* pGetName)(void*) = nullptr;
static void* pWeaponClass = nullptr;

static int nControllerPawn = 0;
static int nPawnWeapon = 0;
static int nWeaponTraceAccuracy = 0;
static int nWeaponVarAccuracy = 0;
static int nWeaponSlave = 0;

static float fSpreadScale = 1.0f;
static SafetyHookInline shPlayerTick{};

template <typename T>
static T& Field(void* pObject, int nOffset)
{
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(pObject) + nOffset);
}

static void ScaleWeapon(void* pWeapon)
{
    if (!pWeapon || !pIsA(pWeapon, nullptr, pWeaponClass))
        return;

    auto pClass = Field<void*>(pWeapon, nOffsetClass);
    auto pDefault = pClass ? pGetDefaultObject(pClass, nullptr) : nullptr;
    if (!pDefault)
        return;

    const auto fTarget = Field<float>(pDefault, nWeaponTraceAccuracy) * fSpreadScale;
    auto& fTrace = Field<float>(pWeapon, nWeaponTraceAccuracy);
    if (fTrace == fTarget)
        return;

    // Carry the current spread over in proportion, so changing the setting mid-burst is seamless.
    auto& fVar = Field<float>(pWeapon, nWeaponVarAccuracy);
    if (fTrace > 0.0f)
        fVar = fVar * (fTarget / fTrace);
    fTrace = fTarget;
    LogInfo("WeaponSpread: {} spread {} (stock {})", pGetName(pClass), fTarget, Field<float>(pDefault, nWeaponTraceAccuracy));
}

static int __fastcall PlayerTick(void* pThis, void*, float fDelta, int nTickType)
{
    const auto nResult = shPlayerTick.fastcall<int>(pThis, nullptr, fDelta, nTickType);

    if (auto pPawn = Field<void*>(pThis, nControllerPawn))
    {
        if (auto pWeapon = Field<void*>(pPawn, nPawnWeapon))
        {
            ScaleWeapon(pWeapon);
            ScaleWeapon(Field<void*>(pWeapon, nWeaponSlave));
        }
    }
    return nResult;
}

static int PropertyOffset(void* pProperty)
{
    return pProperty ? Field<int>(pProperty, nOffsetPropertyOffset) : 0;
}

static void Init()
{
    auto hCore = GetModuleHandleW(L"Core.dll");
    auto hEngine = GetModuleHandleW(L"Engine.dll");
    auto pFind = reinterpret_cast<StaticFindObject_t>(GetProcAddress(hCore, "?StaticFindObject@UObject@@SAPAV1@PAVUClass@@PAV1@PBDH@Z"));
    pGetDefaultObject = reinterpret_cast<GetDefaultObject_t>(GetProcAddress(hCore, "?GetDefaultObject@UClass@@QAEPAVUObject@@XZ"));
    pGetName = reinterpret_cast<decltype(pGetName)>(GetProcAddress(hCore, "?GetName@UObject@@QBEPBDXZ"));
    pIsA = reinterpret_cast<IsA_t>(GetProcAddress(hCore, "?IsA@UObject@@QBEHPAVUClass@@@Z"));
    auto pWeaponStatic = reinterpret_cast<StaticClass_t>(GetProcAddress(hEngine, "?StaticClass@AWeapon@@SAPAVUClass@@XZ"));
    auto pPawnStatic = reinterpret_cast<StaticClass_t>(GetProcAddress(hEngine, "?StaticClass@APawn@@SAPAVUClass@@XZ"));
    auto pControllerStatic = reinterpret_cast<StaticClass_t>(GetProcAddress(hEngine, "?StaticClass@AController@@SAPAVUClass@@XZ"));
    auto pTick = GetProcAddress(hEngine, "?Tick@APlayerController@@UAEHMW4ELevelTick@@@Z");

    if (!pFind || !pGetDefaultObject || !pIsA || !pGetName || !pWeaponStatic || !pPawnStatic || !pControllerStatic || !pTick)
    {
        LogWarn("WeaponSpread: engine exports not found, weapon spread is stock");
        return;
    }

    pWeaponClass = pWeaponStatic();
    auto pPropPawn = pFind(nullptr, pControllerStatic(), "Pawn", 0);
    auto pPropWeapon = pFind(nullptr, pPawnStatic(), "Weapon", 0);
    auto pPropTrace = pFind(nullptr, pWeaponClass, "TraceAccuracy", 0);
    auto pPropVar = pFind(nullptr, pWeaponClass, "fVarAccuracy", 0);
    auto pPropSlave = pFind(nullptr, pWeaponClass, "MySlave", 0);
    if (!pPropPawn || !pPropWeapon || !pPropTrace || !pPropVar || !pPropSlave)
    {
        LogWarn("WeaponSpread: weapon properties not found, weapon spread is stock");
        return;
    }

    // Where UProperty keeps its offset: the one field that puts fVarAccuracy two floats after
    // TraceAccuracy (iBurstCount sits between them in Weapon.uc).
    for (int o = 0x28; o < 0x60 && !nOffsetPropertyOffset; o += 4)
    {
        const auto t = Field<int>(pPropTrace, o), v = Field<int>(pPropVar, o);
        if (t > 0x28 && t < 0x2000 && v == t + 8)
            nOffsetPropertyOffset = o;
    }
    if (!nOffsetPropertyOffset)
    {
        LogWarn("WeaponSpread: property offset field not found, weapon spread is stock");
        return;
    }

    nControllerPawn = PropertyOffset(pPropPawn);
    nPawnWeapon = PropertyOffset(pPropWeapon);
    nWeaponTraceAccuracy = PropertyOffset(pPropTrace);
    nWeaponVarAccuracy = PropertyOffset(pPropVar);
    nWeaponSlave = PropertyOffset(pPropSlave);

    // TraceAccuracy, iBurstCount, fVarAccuracy are declared back to back in Weapon.uc.
    const auto bSane = [](int n) { return n >= 0x28 && n < 0x2000 && (n & 3) == 0; };
    if (!bSane(nControllerPawn) || !bSane(nPawnWeapon) || !bSane(nWeaponTraceAccuracy) || !bSane(nWeaponSlave) ||
        nWeaponVarAccuracy != nWeaponTraceAccuracy + 8)
    {
        LogWarn("WeaponSpread: unexpected property layout at {:#x} ({:#x} {:#x} {:#x} {:#x} {:#x}), weapon spread is stock", nOffsetPropertyOffset,
            nControllerPawn, nPawnWeapon, nWeaponTraceAccuracy, nWeaponVarAccuracy, nWeaponSlave);
        return;
    }

    shPlayerTick = safetyhook::create_inline(pTick, PlayerTick);
    if (!shPlayerTick)
    {
        LogWarn("WeaponSpread: could not hook the player tick, weapon spread is stock");
        return;
    }

    ApplyAndWatch([]()
    {
        fSpreadScale = MongooseFixSettings.GetInt(PREF_WEAPONSPREAD) / 100.0f;
        LogInfo("WeaponSpread: player weapon spread at {}% of stock", MongooseFixSettings.GetInt(PREF_WEAPONSPREAD));
    });
}

class WeaponSpread
{
public:
    WeaponSpread()
    {
        MongooseFix::onEngineInitEvent() += []() { Init(); };
    }
} WeaponSpread;
