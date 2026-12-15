module;

#include <common.hxx>

export module autosave;

import common;
import settings;
import logging;

// Auto save. XIII only keeps the last checkpoint in memory: USaveGameDevice::SaveAtCheckpoint
// stores it in the device (compressed state at +0x30, its description, the level name, at +0x3C),
// and nothing reaches the profile on disk until the player saves from the pause menu. Quit, crash or
// load an older save without doing that and every checkpoint since is gone.
//
// So each successful SaveAtCheckpoint queues a write of that state to one save slot, through the
// same device calls the Save menu makes (RequestWriteSlot with "use the latest checkpoint" set).
// The device runs one operation at a time from its Tick, and an operation stays at the head of the
// queue until its Is...Finished call is made, so everything here runs from the device's own Tick,
// starts only when the queue is empty, and always collects its result.
//
// The slot is checked first: it is written only if it is empty or holds an earlier auto save, never
// over a save the player made there.

static constexpr auto szPrefix = "Auto: ";
static constexpr auto nPrefixLength = 6;
static constexpr auto nOpWriteSlot = 10;
static constexpr auto nOpGetDescription = 6;
static constexpr auto nResultNoFile = -1;      // no profile file to open, e.g. a map started from the command line
static constexpr auto nResultEmptySlot = -2;
static constexpr auto nMaxStateBytes = 1800;    // a slot is 2048 bytes; real saves are about 400

struct FString
{
    char* pData;
    int nNum;
    int nMax;
};

using FStringCtor_t = void(__thiscall*)(FString*, const char*);
using FStringDefault_t = void(__thiscall*)(FString*);
using FStringDtor_t = void(__thiscall*)(FString*);
using RequestWriteSlot_t = int(__thiscall*)(void* pDevice, int nSlot, FString* pDescription, int bLatest);
using IsFinished_t = int(__thiscall*)(void* pDevice, int* pResult);
using RequestDescription_t = int(__thiscall*)(void* pDevice, int nSlot);
using IsDescriptionFinished_t = int(__thiscall*)(void* pDevice, int* pResult, FString* pDescription);
using GetCurrentOperation_t = int(__thiscall*)(void* pDevice);

static FStringCtor_t pFStringCtor = nullptr;
static FStringDefault_t pFStringDefault = nullptr;
static FStringDtor_t pFStringDtor = nullptr;
static RequestWriteSlot_t pRequestWriteSlot = nullptr;
static IsFinished_t pIsWriteSlotFinished = nullptr;
static RequestDescription_t pRequestDescription = nullptr;
static IsDescriptionFinished_t pIsDescriptionFinished = nullptr;
static GetCurrentOperation_t pGetCurrentOperation = nullptr;

static SafetyHookInline shSaveAtCheckpoint{};
static SafetyHookInline shDeviceTick{};

static std::atomic<int> nAutoSave = 1;
static std::atomic<int> nAutoSaveSlot = 10;

enum class Step { Idle, Checking, Writing };
static Step eStep = Step::Idle;
static bool bPending = false;
static int nSlotInUse = -1;
static bool bWarnedSlotTaken = false;

static bool StartsWithPrefix(const FString& description)
{
    return description.pData && description.nNum > nPrefixLength && std::strncmp(description.pData, szPrefix, nPrefixLength) == 0;
}

static void RequestWrite(void* pDevice)
{
    auto pDeviceBytes = static_cast<uint8_t*>(pDevice);
    const auto& state = *reinterpret_cast<FString*>(pDeviceBytes + 0x30);   // TArray<BYTE>, same layout
    const auto& checkpoint = *reinterpret_cast<FString*>(pDeviceBytes + 0x3C);

    if (state.nNum <= 0 || state.nNum > nMaxStateBytes)
    {
        LogWarn("AutoSave: checkpoint state is {} bytes, not written", state.nNum);
        eStep = Step::Idle;
        return;
    }

    std::string sDescription = szPrefix;
    if (checkpoint.pData && checkpoint.nNum > 1)
        sDescription.append(checkpoint.pData, std::strlen(checkpoint.pData));

    FString description;
    pFStringCtor(&description, sDescription.c_str());
    const auto bQueued = pRequestWriteSlot(pDevice, nSlotInUse, &description, 1);
    pFStringDtor(&description);

    eStep = bQueued ? Step::Writing : Step::Idle;
    if (!bQueued)
        LogWarn("AutoSave: the game refused to write slot {}", nSlotInUse + 1);
}

static void Advance(void* pDevice)
{
    switch (eStep)
    {
    case Step::Idle:
    {
        if (!bPending || pGetCurrentOperation(pDevice) != 0)
            return;

        bPending = false;
        if (!nAutoSave)
            return;

        nSlotInUse = std::clamp(nAutoSaveSlot.load(), 1, 10) - 1;
        if (pRequestDescription(pDevice, nSlotInUse))
            eStep = Step::Checking;
        return;
    }
    case Step::Checking:
    {
        auto nResult = 0;
        FString description;
        pFStringDefault(&description);

        if (pIsDescriptionFinished(pDevice, &nResult, &description))
        {
            const auto bFree = nResult == nResultEmptySlot || (nResult >= 0 && StartsWithPrefix(description));
            if (bFree)
            {
                bWarnedSlotTaken = false;
                RequestWrite(pDevice);
            }
            else
            {
                eStep = Step::Idle;
                if (nResult == nResultNoFile)
                    LogWarn("AutoSave: no profile save file to write to");
                else if (!bWarnedSlotTaken)
                {
                    bWarnedSlotTaken = true;
                    LogWarn("AutoSave: slot {} holds your own save, so it is left alone (result {})", nSlotInUse + 1, nResult);
                }
            }
        }

        pFStringDtor(&description);
        return;
    }
    case Step::Writing:
    {
        auto nResult = 0;
        if (pIsWriteSlotFinished(pDevice, &nResult))
        {
            eStep = Step::Idle;
            if (nResult < 0)
                LogWarn("AutoSave: writing slot {} failed (result {})", nSlotInUse + 1, nResult);
            else
                LogInfo("AutoSave: checkpoint saved to slot {}", nSlotInUse + 1);
        }
        return;
    }
    }
}

static int __fastcall SaveAtCheckpoint(void* pDevice, void*, void* pTag, void* pDescription)
{
    const auto nSaved = shSaveAtCheckpoint.thiscall<int>(pDevice, pTag, pDescription);
    if (nSaved)
        bPending = true;
    return nSaved;
}

static void __fastcall DeviceTick(void* pDevice, void*, float fDelta)
{
    shDeviceTick.thiscall<void>(pDevice, fDelta);
    Advance(pDevice);
}

template<class T>
static bool Resolve(T& target, HMODULE hModule, const char* szName)
{
    target = reinterpret_cast<T>(GetProcAddress(hModule, szName));
    return target != nullptr;
}

static void InitWinDrv()
{
    const auto hCore = GetModuleHandleW(L"Core.dll");
    const auto hEngine = GetModuleHandleW(L"Engine.dll");
    const auto hWinDrv = GetModuleHandleW(L"WinDrv.dll");
    if (!hCore || !hEngine || !hWinDrv)
    {
        LogWarn("AutoSave: game modules not loaded, auto save is off");
        return;
    }

    void* pSaveAtCheckpoint = nullptr;
    void* pTick = nullptr;

    const auto bResolved =
        Resolve(pFStringCtor, hCore, "??0FString@@QAE@PBD@Z") &&
        Resolve(pFStringDefault, hCore, "??0FString@@QAE@XZ") &&
        Resolve(pFStringDtor, hCore, "??1FString@@QAE@XZ") &&
        Resolve(pRequestWriteSlot, hEngine, "?RequestWriteSlot@USaveGameDevice@@UAEHHAAVFString@@H@Z") &&
        Resolve(pIsWriteSlotFinished, hEngine, "?IsWriteSlotFinished@USaveGameDevice@@UAEHPAH@Z") &&
        Resolve(pRequestDescription, hEngine, "?RequestGetSlotContentDescription@USaveGameDevice@@UAEHH@Z") &&
        Resolve(pIsDescriptionFinished, hEngine, "?IsGetSlotContentDescriptionFinished@USaveGameDevice@@UAEHPAHPAVFString@@@Z") &&
        Resolve(pGetCurrentOperation, hEngine, "?GetCurrentOperation@USaveGameDevice@@QAE?AW4eOperationToExecute@@XZ") &&
        Resolve(pSaveAtCheckpoint, hEngine, "?SaveAtCheckpoint@USaveGameDevice@@QAEHAAVFString@@0@Z") &&
        Resolve(pTick, hWinDrv, "?Tick@UPCSaveGameDevice@@UAEXM@Z");


    if (!bResolved)
    {
        LogWarn("AutoSave: save functions not found, auto save is off");
        return;
    }

    shSaveAtCheckpoint = safetyhook::create_inline(pSaveAtCheckpoint, SaveAtCheckpoint);
    shDeviceTick = safetyhook::create_inline(pTick, DeviceTick);

    if (shSaveAtCheckpoint && shDeviceTick)
        LogInfo("AutoSave: ready");
    else
        LogWarn("AutoSave: hooks failed, auto save is off");
}

class AutoSave
{
public:
    AutoSave()
    {
        MongooseFix::onInitEvent() += []()
        {
            BindInt(nAutoSave, PREF_AUTOSAVE);
            BindInt(nAutoSaveSlot, PREF_AUTOSAVESLOT);
        };
        // WinDrv is loaded after Core and Engine, so all three are there by now.
        MongooseFix::onWinDrvInitEvent() += []() { InitWinDrv(); };
    }
} AutoSave;
