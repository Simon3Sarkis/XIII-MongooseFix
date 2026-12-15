module;

#include <common.hxx>

export module shadowres;

import common;
import settings;
import logging;

// AShadowProjector::UpdateShadow sizes the render target a character's shadow is drawn into as
// ShadowScale * 200 texels on each axis, a small texture stretched over
// the floor: blocky, smeared edges at any modern resolution. The 200 is a constant shared with six
// unrelated sites in Engine.dll, so rather than change it, the two FMULs that size the shadow are
// pointed at a value of our own. UpdateShadow reads it every update, so a change applies live.
static constexpr auto fStockTexelsPerScale = 200.0f;
static float fTexelsPerScale = fStockTexelsPerScale;

static void Apply()
{
    // 1x stock, up to 8x. Past that the render target outgrows what a shadow needs.
    const auto nMultiplier = MongooseFixSettings.GetInt(PREF_SHADOWRESOLUTION);
    fTexelsPerScale = fStockTexelsPerScale * static_cast<float>(nMultiplier);
}

static void Init()
{
    // FLD [esi+ShadowScale]; FMUL [200.0f]; CALL ftol; MOV reg,[esi+ShadowTexture]; MOV [reg+USize|VSize],eax
    auto pattern = module_pattern(L"Engine.dll", "D9 86 94 03 00 00 D8 0D ? ? ? ? E8 ? ? ? ? 8B ? 84 03 00 00 89 ? ?");
    if (pattern.size() != 2)
    {
        LogWarn("ShadowRes: found {} shadow size sites instead of 2, shadow resolution is stock", pattern.size());
        return;
    }

    for (size_t i = 0; i < 2; ++i)
    {
        auto pOperand = pattern.get(i).get<float*>(8);
        if (**pOperand != fStockTexelsPerScale)
        {
            LogWarn("ShadowRes: shadow size constant is not 200, shadow resolution is stock");
            return;
        }
    }

    for (size_t i = 0; i < 2; ++i)
        injector::WriteMemory<float*>(pattern.get(i).get<float*>(8), &fTexelsPerScale, true);

    ApplyAndWatch([]()
    {
        Apply();
        LogInfo("ShadowRes: character shadows at {}x resolution", MongooseFixSettings.GetInt(PREF_SHADOWRESOLUTION));
    });
}

class ShadowRes
{
public:
    ShadowRes()
    {
        MongooseFix::onEngineInitEvent() += []() { Init(); };
    }
} ShadowRes;
