module;

#include <common.hxx>
#include <string>
#include <string_view>

export module buttonprompts;

import common;
import settings;
import logging;
import controller;

// Controller button prompts in text. The PC tutorial messages name actions, not keys: press "ACTION",
// keep "FIRE" pressed, use "Alt FIRE" to zoom, with straight or curly quotes. While the last input
// came from a pad they are drawn with the button the current layout puts that action on.
//
// Swapped where every canvas string is drawn and measured, so wrapping and centring see the same
// text that is drawn. The menu help bar's icons are textures: textures/prompts in texturepack.ixx.

struct Prompt
{
    std::string_view svAction;
    const char* aXbox[4];     // per layout: Classic Halo, Goofy Halo, Classic XIII, Goofy XIII
    const char* aPlayStation[4];
};

// controller.ixx's aLayouts: Halo puts Grab on Joy3 (X) and AltFire on the left trigger, XIII puts
// Grab on Joy1 (A) and AltFire on Joy4 (Y). Fire is the right trigger everywhere.
// Longest first: "Alt FIRE" must win over "FIRE".
static constexpr Prompt aPrompts[] =
{
    { "Alt FIRE", { "LT", "LT", "Y", "Y" }, { "L2", "L2", "Triangle", "Triangle" } },
    { "ACTION",   { "X", "X", "A", "A" },   { "Square", "Square", "Cross", "Cross" } },
    { "FIRE",     { "RT", "RT", "RT", "RT" }, { "R2", "R2", "R2", "R2" } },
};

static bool IsQuote(unsigned char c)
{
    return c == '"' || c == 0x93 || c == 0x94 || c == 0xAB || c == 0xBB;
}

// The text to draw instead, or null to draw the original.
static const char* Swap(const char* szText)
{
    if (!szText)
        return nullptr;

    const auto nStyle = MongooseFixSettings.GetInt(PREF_BUTTONPROMPTS);
    if (nStyle < 1 || nStyle > 2 || !PadInputActive())
        return nullptr;

    // Cheap reject for the thousands of strings a frame that name no action.
    if (!std::strstr(szText, "ACTION") && !std::strstr(szText, "FIRE"))
        return nullptr;

    const auto nLayout = std::clamp(MongooseFixSettings.GetInt(PREF_PADLAYOUT), 0, 3);
    const std::string_view svText(szText);

    thread_local std::string sOut;
    sOut.clear();
    bool bChanged = false;

    for (size_t i = 0; i < svText.size();)
    {
        bool bMatched = false;
        if (IsQuote(static_cast<unsigned char>(svText[i])))
        {
            for (const auto& prompt : aPrompts)
            {
                const auto nEnd = i + 1 + prompt.svAction.size();
                if (nEnd < svText.size() && svText.compare(i + 1, prompt.svAction.size(), prompt.svAction) == 0
                    && IsQuote(static_cast<unsigned char>(svText[nEnd])))
                {
                    sOut += '[';
                    sOut += nStyle == 1 ? prompt.aXbox[nLayout] : prompt.aPlayStation[nLayout];
                    sOut += ']';
                    i = nEnd + 1;
                    bMatched = bChanged = true;
                    break;
                }
            }
        }
        if (!bMatched)
            sOut += svText[i++];
    }

    return bChanged ? sOut.c_str() : nullptr;
}

static SafetyHookInline shWrappedPrint{};
static SafetyHookInline shClippedPrint{};
static SafetyHookInline shClippedStrLen{};

// void __cdecl UCanvas::WrappedPrint(ERenderStyle, INT& XL, INT& YL, UFont*, UBOOL bCenter, const TCHAR*)
static void __cdecl WrappedPrint(void* pThis, int nStyle, int* pXL, int* pYL, void* pFont, int bCenter, const char* szText)
{
    const auto szSwap = Swap(szText);
    shWrappedPrint.ccall<void>(pThis, nStyle, pXL, pYL, pFont, bCenter, szSwap ? szSwap : szText);
}

// void UCanvas::ClippedPrint(UFont*, FLOAT ScaleX, FLOAT ScaleY, UBOOL bCheckHotKey, const TCHAR*)
static void __fastcall ClippedPrint(void* pThis, void*, void* pFont, float fScaleX, float fScaleY, int bHotKey, const char* szText)
{
    const auto szSwap = Swap(szText);
    shClippedPrint.thiscall<void>(pThis, pFont, fScaleX, fScaleY, bHotKey, szSwap ? szSwap : szText);
}

// void UCanvas::ClippedStrLen(UFont*, FLOAT ScaleX, FLOAT ScaleY, INT& XL, INT& YL, const TCHAR*)
static void __fastcall ClippedStrLen(void* pThis, void*, void* pFont, float fScaleX, float fScaleY, int* pXL, int* pYL, const char* szText)
{
    const auto szSwap = Swap(szText);
    shClippedStrLen.thiscall<void>(pThis, pFont, fScaleX, fScaleY, pXL, pYL, szSwap ? szSwap : szText);
}

static void Init()
{
    auto hEngine = GetModuleHandleW(L"Engine.dll");
    auto pWrapped = GetProcAddress(hEngine, "?WrappedPrint@UCanvas@@AAAXW4ERenderStyle@@AAH1PAVUFont@@HPBD@Z");
    auto pClipped = GetProcAddress(hEngine, "?ClippedPrint@UCanvas@@UAEXPAVUFont@@MMHPBD@Z");
    auto pClippedLen = GetProcAddress(hEngine, "?ClippedStrLen@UCanvas@@UAEXPAVUFont@@MMAAH1PBD@Z");

    if (pWrapped)
        shWrappedPrint = safetyhook::create_inline(pWrapped, WrappedPrint);
    if (pClipped)
        shClippedPrint = safetyhook::create_inline(pClipped, ClippedPrint);
    if (pClippedLen)
        shClippedStrLen = safetyhook::create_inline(pClippedLen, ClippedStrLen);

    if (!shWrappedPrint || !shClippedPrint || !shClippedStrLen)
        LogWarn("ButtonPrompts: canvas text functions not hooked, tutorial messages keep action names");
}

class ButtonPrompts
{
public:
    ButtonPrompts()
    {
        MongooseFix::onEngineInitEvent() += []() { Init(); };
    }
} ButtonPrompts;
