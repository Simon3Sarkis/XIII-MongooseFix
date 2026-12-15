#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <mutex>

import common;
import settings;
import logging;
import display;
import aniso;
import msaa;
import crtgamma;
import dx9;
import internalres;
import fov;
import maxfps;
import fpsfixes;
import rawmouse;
import controller;
import comicpanels;
import crashdump;
import blurfix;
import menuscale;
import mongoosemenu;
import hudscale;
import fmv;
import introskip;
import exitfix;
import cheats;
import texturepack;
import shadowres;
import weaponspread;
import buttonprompts;
import updatecheck;

// Windows display scaling. A game that is not per-monitor DPI aware is drawn at the DPI Windows had
// at sign-in and stretched by the difference, so a scale changed since then (or a "High DPI" compat
// flag) blows the borderless window past the screen edges. Per-monitor aware, the game sees real
// pixels on every monitor and nothing is stretched. The process call fails when a compat flag or
// manifest already decided; the thread call still wins for the windows this thread creates, and the
// game's window is created on the thread that loads the plugin.
static int nDpiResult = 0;

static void MakeDpiAware()
{
    using SetCtx_t = BOOL(WINAPI*)(HANDLE);
    using SetThreadCtx_t = HANDLE(WINAPI*)(HANDLE);
    const auto hUser = GetModuleHandleW(L"user32.dll");
    if (!hUser)
        return;

    const auto pfnProcess = reinterpret_cast<SetCtx_t>(GetProcAddress(hUser, "SetProcessDpiAwarenessContext"));
    const auto pfnThread = reinterpret_cast<SetThreadCtx_t>(GetProcAddress(hUser, "SetThreadDpiAwarenessContext"));
    const auto hPerMonitorV2 = reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)); // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2

    if (pfnProcess && pfnProcess(hPerMonitorV2))
    {
        nDpiResult = 1;
        return;
    }
    if (pfnThread && pfnThread(hPerMonitorV2))
    {
        nDpiResult = 2;
        return;
    }
    if (SetProcessDPIAware())
        nDpiResult = 3;
}

void Init()
{
    CSettings::ReadIniSettings();
    MongooseFix::onStartupPromptEvent().executeAll();
    MongooseFix::onInitEvent().executeAll();
    switch (nDpiResult)
    {
    case 1: LogInfo("DPI: per-monitor aware (process)"); break;
    case 2: LogInfo("DPI: per-monitor aware (game thread)"); break;
    case 3: LogInfo("DPI: system aware (old Windows)"); break;
    default: LogWarn("DPI: awareness could not be set, Windows may stretch the game"); break;
    }
}

extern "C"
{
    void __declspec(dllexport) InitializeASI()
    {
        std::call_once(CallbackHandler::flag, []()
        {
            MakeDpiAware();
            CallbackHandler::RegisterCallback(Init);
            CallbackHandler::RegisterCallback(L"Engine.dll", []() { MongooseFix::onEngineInitEvent().executeAll(); });
            CallbackHandler::RegisterCallback(L"D3DDrv.dll", []() { MongooseFix::onD3DDrvInitEvent().executeAll(); });
            CallbackHandler::RegisterCallback(L"GUI.dll", []() { MongooseFix::onGUIInitEvent().executeAll(); });
            CallbackHandler::RegisterCallback(L"Core.dll", []() { MongooseFix::onCoreInitEvent().executeAll(); });
            CallbackHandler::RegisterCallback(L"WinDrv.dll", []() { MongooseFix::onWinDrvInitEvent().executeAll(); });
            CallbackHandler::RegisterCallback(L"Window.dll", []() { MongooseFix::onWindowInitEvent().executeAll(); });
        });
    }
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        // Ultimate ASI Loader calls InitializeASI itself. Nothing else does.
        if (!IsUALPresent()) { InitializeASI(); }
    }
    if (reason == DLL_PROCESS_DETACH)
    {
        MongooseFix::onShutdownEvent().executeAll();
    }
    return TRUE;
}
