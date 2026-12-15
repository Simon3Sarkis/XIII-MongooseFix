module;

#include <common.hxx>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <condition_variable>
#include <deque>

export module texturepack;

import common;
import settings;
import display;
import logging;
import controller;

// Texture dump and replace.
//
// Every texture the game binds is identified by a 64-bit hash of its top mip, read back once at its
// first SetTexture and again after the game writes to it. With DumpTextures on, the top mip goes to
// system\textures\dump as a .dds named <w>x<h>_<format>_<hash>.dds. Any .dds in
// system\textures\replace whose name ends in _<hash>.dds is bound in place of the original; it may be
// any size and carry its own mip chain, since the engine works in normalised texture coordinates.
//
// Everything is hooked on the implementation, not the object, so it holds for the Direct3D 8 runtime
// and for d3d8to9 alike, and survives device recreation.

// IDirect3DDevice8 slots.
static constexpr auto nDevCreateTexture = 20;
static constexpr auto nDevSetTexture = 61;
// IDirect3DTexture8 slots.
static constexpr auto nTexRelease = 2;
static constexpr auto nTexGetType = 10;
static constexpr auto nTexGetLevelCount = 13;
static constexpr auto nTexGetLevelDesc = 14;
static constexpr auto nTexLockRect = 16;
static constexpr auto nTexUnlockRect = 17;

static constexpr uint32_t D3DRTYPE_TEXTURE = 3;
static constexpr uint32_t D3DPOOL_DEFAULT = 0;
static constexpr uint32_t D3DPOOL_MANAGED = 1;
static constexpr uint32_t D3DUSAGE_RENDERTARGET = 0x1;
static constexpr uint32_t D3DUSAGE_DEPTHSTENCIL = 0x2;
static constexpr uint32_t D3DUSAGE_DYNAMIC = 0x200;
static constexpr uint32_t D3DLOCK_READONLY = 0x10;

static constexpr uint32_t FourCC(char a, char b, char c, char d)
{
    return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24);
}

static constexpr uint32_t FMT_A8R8G8B8 = 21;
static constexpr uint32_t FMT_X8R8G8B8 = 22;
static constexpr uint32_t FMT_R5G6B5 = 23;
static constexpr uint32_t FMT_X1R5G5B5 = 24;
static constexpr uint32_t FMT_A1R5G5B5 = 25;
static constexpr uint32_t FMT_A4R4G4B4 = 26;
static constexpr uint32_t FMT_A8 = 28;
static constexpr uint32_t FMT_L8 = 50;
static constexpr uint32_t FMT_A8L8 = 51;
static constexpr uint32_t FMT_DXT1 = FourCC('D', 'X', 'T', '1');
static constexpr uint32_t FMT_DXT2 = FourCC('D', 'X', 'T', '2');
static constexpr uint32_t FMT_DXT3 = FourCC('D', 'X', 'T', '3');
static constexpr uint32_t FMT_DXT4 = FourCC('D', 'X', 'T', '4');
static constexpr uint32_t FMT_DXT5 = FourCC('D', 'X', 'T', '5');

struct SurfaceDesc8
{
    uint32_t Format, Type, Usage, Pool, Size, MultiSampleType, Width, Height;
};

struct LockedRect
{
    int32_t Pitch;
    void* pBits;
};

struct FormatInfo
{
    const char* szName;
    bool bBlock;          // 4x4 blocks
    uint32_t nBytes;      // per pixel, or per block
    // DDS pixel format: fourcc or masks
    uint32_t nFourCC, nFlags, nBits, nR, nG, nB, nA;
};

static constexpr uint32_t DDPF_ALPHAPIXELS = 0x1, DDPF_ALPHA = 0x2, DDPF_FOURCC = 0x4, DDPF_RGB = 0x40, DDPF_LUMINANCE = 0x20000;

static const FormatInfo* GetFormatInfo(uint32_t nFormat)
{
    static const std::unordered_map<uint32_t, FormatInfo> formats =
    {
        { FMT_A8R8G8B8, { "argb8", false, 4, 0, DDPF_RGB | DDPF_ALPHAPIXELS, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000 } },
        { FMT_X8R8G8B8, { "xrgb8", false, 4, 0, DDPF_RGB, 32, 0xFF0000, 0xFF00, 0xFF, 0 } },
        { FMT_R5G6B5,   { "r5g6b5", false, 2, 0, DDPF_RGB, 16, 0xF800, 0x7E0, 0x1F, 0 } },
        { FMT_X1R5G5B5, { "x1r5g5b5", false, 2, 0, DDPF_RGB, 16, 0x7C00, 0x3E0, 0x1F, 0 } },
        { FMT_A1R5G5B5, { "a1r5g5b5", false, 2, 0, DDPF_RGB | DDPF_ALPHAPIXELS, 16, 0x7C00, 0x3E0, 0x1F, 0x8000 } },
        { FMT_A4R4G4B4, { "a4r4g4b4", false, 2, 0, DDPF_RGB | DDPF_ALPHAPIXELS, 16, 0xF00, 0xF0, 0xF, 0xF000 } },
        { FMT_A8,       { "a8", false, 1, 0, DDPF_ALPHA, 8, 0, 0, 0, 0xFF } },
        { FMT_L8,       { "l8", false, 1, 0, DDPF_LUMINANCE, 8, 0xFF, 0, 0, 0 } },
        { FMT_A8L8,     { "a8l8", false, 2, 0, DDPF_LUMINANCE | DDPF_ALPHAPIXELS, 16, 0xFF, 0, 0, 0xFF00 } },
        { FMT_DXT1,     { "dxt1", true, 8, FMT_DXT1, DDPF_FOURCC, 0, 0, 0, 0, 0 } },
        { FMT_DXT2,     { "dxt2", true, 16, FMT_DXT2, DDPF_FOURCC, 0, 0, 0, 0, 0 } },
        { FMT_DXT3,     { "dxt3", true, 16, FMT_DXT3, DDPF_FOURCC, 0, 0, 0, 0, 0 } },
        { FMT_DXT4,     { "dxt4", true, 16, FMT_DXT4, DDPF_FOURCC, 0, 0, 0, 0, 0 } },
        { FMT_DXT5,     { "dxt5", true, 16, FMT_DXT5, DDPF_FOURCC, 0, 0, 0, 0, 0 } },
    };
    auto it = formats.find(nFormat);
    return it == formats.end() ? nullptr : &it->second;
}

static void RowLayout(const FormatInfo& info, uint32_t w, uint32_t h, uint32_t& nRowBytes, uint32_t& nRows)
{
    if (info.bBlock)
    {
        nRowBytes = (std::max)(1u, (w + 3) / 4) * info.nBytes;
        nRows = (std::max)(1u, (h + 3) / 4);
    }
    else
    {
        nRowBytes = w * info.nBytes;
        nRows = h;
    }
}

template<class R, class... Args>
static R VCall(void* pObject, int nSlot, Args... args)
{
    auto pfn = reinterpret_cast<R(__stdcall*)(void*, Args...)>((*reinterpret_cast<void***>(pObject))[nSlot]);
    return pfn(pObject, args...);
}

struct PendingLoad
{
    std::filesystem::path path;
    std::atomic<int> nStatus = 0;      // 0 reading, 1 ready, 2 failed
    std::vector<uint8_t> data;
};

// What is known about one of the game's textures.
struct TexState
{
    bool bKnown = false;      // hashed since the last write
    bool bIgnored = false;    // never touched: written to too often, or not a plain texture
    int nWrites = 0;          // level 0 write locks
    void* pReplacement = nullptr;
    uint64_t nReplaceHash = 0;
    bool bPending = false;      // replacement still being read
    uint64_t nBaseHash = 0;     // the original's own hash, once known
};

static std::mutex mtx;
static std::unordered_map<void*, TexState> mTextures;

// Replacement files by hash, and the textures made from them on the current device.
static std::unordered_map<uint64_t, std::filesystem::path> mReplaceFiles;
// Variant sets: folders of files named like replace's, drawn instead while their condition holds.
//   prompts/xbox, prompts/ps   controller button prompts, while the last input came from a pad
//   crosshair/dot              the Dot crosshair style
// Keyed apart from mReplaceFiles by a per-set salt, so both versions can be resident at once and
// switching is just a rebind. Checked in order; the first set that is on and has the texture wins.
struct VariantSet
{
    const wchar_t* szFolder;
    uint64_t nSalt;
    bool (*Active)();
};
static const VariantSet aVariantSets[] =
{
    { L"prompts/xbox", 0x50524F4D50545801ull, []() { return MongooseFixSettings.GetInt(PREF_BUTTONPROMPTS) == 1 && PadInputActive(); } },
    { L"prompts/ps",   0x50524F4D50545302ull, []() { return MongooseFixSettings.GetInt(PREF_BUTTONPROMPTS) == 2 && PadInputActive(); } },
    { L"crosshair/dot", 0x43524F5353444F54ull, []() { return MongooseFixSettings.GetInt(PREF_CROSSHAIR) == 1; } },
};
static std::unordered_map<uint64_t, std::filesystem::path> mVariantFiles;
static std::filesystem::path pathTextures;
// Shared by every original with the same hash, released when the last of them goes, so a level
// change frees the last level's replacements. The game is a 32-bit process; keeping them all would
// run it out of address space.
struct Replacement
{
    void* pTexture = nullptr;
    int nUsers = 0;
};
static std::unordered_map<uint64_t, Replacement> mReplaceTextures;
static std::unordered_map<uint64_t, std::shared_ptr<PendingLoad>> mPendingLoads;
static std::unordered_set<uint64_t> sFailedReplacements;
static std::unordered_set<uint64_t> sDumped;
static void* pReplaceDevice = nullptr;

static std::atomic<bool> bDump = false;
static std::atomic<bool> bReplace = false;
static std::atomic<bool> bRescanPending = false;
static std::filesystem::path pathDump, pathReplace;

static SafetyHookInline shSetTexture{};
static SafetyHookInline shLockRect{};
static SafetyHookInline shRelease{};
static void* pHookedSetTexture = nullptr;
static void* pHookedLockRect = nullptr;

static thread_local bool bInternal = false;

static void Rescan();

static uint64_t HashBytes(uint64_t h, const uint8_t* p, size_t n)
{
    constexpr uint64_t k = 0x9E3779B97F4A7C15ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8)
    {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h ^= v * 0xC2B2AE3D27D4EB4Full;
        h = ((h << 31) | (h >> 33)) * k;
    }
    for (; i < n; ++i)
    {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

static uint64_t Finalise(uint64_t h)
{
    h ^= h >> 33; h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33; h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return h;
}

static void WriteDDS(const std::filesystem::path& path, const SurfaceDesc8& desc, const FormatInfo& info,
    const std::vector<uint8_t>& data, uint32_t nRowBytes)
{
    uint32_t header[32] = {};
    header[0] = FourCC('D', 'D', 'S', ' ');
    header[1] = 124;
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | (info.bBlock ? 0x80000 : 0x8); // caps height width pixelformat linearsize/pitch
    header[3] = desc.Height;
    header[4] = desc.Width;
    header[5] = info.bBlock ? static_cast<uint32_t>(data.size()) : nRowBytes;
    header[7] = 1;
    header[19] = 32;
    header[20] = info.nFlags;
    header[21] = info.nFourCC;
    header[22] = info.nBits;
    header[23] = info.nR;
    header[24] = info.nG;
    header[25] = info.nB;
    header[26] = info.nA;
    header[27] = 0x1000;

    auto tmp = path;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary);
        f.write(reinterpret_cast<const char*>(header), sizeof(header));
        f.write(reinterpret_cast<const char*>(data.data()), data.size());
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
}

struct DumpJob
{
    std::filesystem::path path;
    SurfaceDesc8 desc{};
    const FormatInfo* pInfo = nullptr;
    uint32_t nRowBytes = 0;
    std::vector<uint8_t> data;
};

static std::mutex mtxDump;
static std::condition_variable cvDump;
static std::deque<DumpJob> qDump;

// Detached, never joined: joining under the loader lock at process exit would hang. Each file is
// written to .tmp and renamed, so a write cut off by exit leaves no half texture behind.
static void QueueDump(DumpJob&& job)
{
    static std::once_flag flag;
    std::call_once(flag, []()
    {
        std::thread([]()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            for (;;)
            {
                DumpJob job;
                {
                    std::unique_lock lock(mtxDump);
                    cvDump.wait(lock, []() { return !qDump.empty(); });
                    job = std::move(qDump.front());
                    qDump.pop_front();
                }
                std::error_code ec;
                if (!std::filesystem::exists(job.path, ec))
                    WriteDDS(job.path, job.desc, *job.pInfo, job.data, job.nRowBytes);
            }
        }).detach();
    });

    {
        std::lock_guard lock(mtxDump);
        qDump.push_back(std::move(job));
    }
    cvDump.notify_one();
}

// Replacement files are read on their own thread. Until one is in memory the original is drawn,
// so a texture coming into view costs the render thread nothing but the upload.
static std::mutex mtxLoad;
static std::condition_variable cvLoad;
static std::deque<std::shared_ptr<PendingLoad>> qLoad;

static void QueueLoad(std::shared_ptr<PendingLoad> load)
{
    static std::once_flag flag;
    std::call_once(flag, []()
    {
        std::thread([]()
        {
            for (;;)
            {
                std::shared_ptr<PendingLoad> job;
                {
                    std::unique_lock lock(mtxLoad);
                    cvLoad.wait(lock, []() { return !qLoad.empty(); });
                    job = std::move(qLoad.front());
                    qLoad.pop_front();
                }
                std::ifstream f(job->path, std::ios::binary);
                job->data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                job->nStatus = job->data.size() >= 128 ? 1 : 2;
            }
        }).detach();
    });

    {
        std::lock_guard lock(mtxLoad);
        qLoad.push_back(std::move(load));
    }
    cvLoad.notify_one();
}

// A replacement .dds: legacy header, DXT1/3/5 or 32-bit ARGB/XRGB, any mip count.
static void* LoadReplacement(void* pDevice, const std::filesystem::path& path, const std::vector<uint8_t>& file)
{
    if (file.size() < 128)
        return nullptr;

    uint32_t header[32];
    std::memcpy(header, file.data(), sizeof(header));
    if (header[0] != FourCC('D', 'D', 'S', ' ') || header[1] != 124)
        return nullptr;

    const uint32_t nHeight = header[3], nWidth = header[4];
    const uint32_t nMips = (std::max)(1u, header[7]);
    const uint32_t nPFFlags = header[20], nFourCC = header[21], nBits = header[22];

    uint32_t nFormat = 0;
    if (nPFFlags & DDPF_FOURCC)
    {
        if (nFourCC == FMT_DXT1 || nFourCC == FMT_DXT3 || nFourCC == FMT_DXT5)
            nFormat = nFourCC;
    }
    else if ((nPFFlags & DDPF_RGB) && nBits == 32 && header[23] == 0xFF0000 && header[24] == 0xFF00 && header[25] == 0xFF)
    {
        nFormat = (nPFFlags & DDPF_ALPHAPIXELS) ? FMT_A8R8G8B8 : FMT_X8R8G8B8;
    }

    const auto* pInfo = GetFormatInfo(nFormat);
    if (!pInfo || !nWidth || !nHeight || nWidth > 8192 || nHeight > 8192)
    {
        LogWarn("TexturePack: {} is not a DXT1/3/5 or 32-bit RGB dds", path.filename().string());
        return nullptr;
    }

    void* pTexture = nullptr;
    if (FAILED(VCall<HRESULT>(pDevice, nDevCreateTexture, nWidth, nHeight, nMips, 0u, nFormat, D3DPOOL_MANAGED, &pTexture)) || !pTexture)
    {
        LogWarn("TexturePack: CreateTexture {}x{} failed for {}", nWidth, nHeight, path.filename().string());
        return nullptr;
    }

    size_t nOffset = 128;
    for (uint32_t nLevel = 0; nLevel < nMips; ++nLevel)
    {
        const uint32_t w = (std::max)(1u, nWidth >> nLevel), h = (std::max)(1u, nHeight >> nLevel);
        uint32_t nRowBytes, nRows;
        RowLayout(*pInfo, w, h, nRowBytes, nRows);
        if (nOffset + size_t(nRowBytes) * nRows > file.size())
        {
            LogWarn("TexturePack: {} is truncated", path.filename().string());
            VCall<ULONG>(pTexture, nTexRelease);
            return nullptr;
        }

        LockedRect rect{};
        if (SUCCEEDED(VCall<HRESULT>(pTexture, nTexLockRect, nLevel, &rect, static_cast<const RECT*>(nullptr), 0u)))
        {
            for (uint32_t y = 0; y < nRows; ++y)
                std::memcpy(static_cast<uint8_t*>(rect.pBits) + size_t(y) * rect.Pitch, file.data() + nOffset + size_t(y) * nRowBytes, nRowBytes);
            VCall<HRESULT>(pTexture, nTexUnlockRect, nLevel);
        }
        nOffset += size_t(nRowBytes) * nRows;
    }

    return pTexture;
}

static void DropReplacements()
{
    const bool bWasInternal = bInternal;
    bInternal = true;
    for (auto& [hash, rep] : mReplaceTextures)
        if (rep.pTexture)
            VCall<ULONG>(rep.pTexture, nTexRelease);
    bInternal = bWasInternal;
    mReplaceTextures.clear();
    mPendingLoads.clear();
    for (auto& [pTexture, state] : mTextures)
    {
        state.pReplacement = nullptr;
        state.bPending = false;
    }
}

// Called with mtx held.
static void Unuse(TexState& state)
{
    state.bPending = false;
    if (!state.pReplacement)
        return;

    auto it = mReplaceTextures.find(state.nReplaceHash);
    if (it != mReplaceTextures.end() && --it->second.nUsers <= 0)
    {
        if (it->second.pTexture)
        {
            const bool bWasInternal = bInternal;
            bInternal = true;
            VCall<ULONG>(it->second.pTexture, nTexRelease);
            bInternal = bWasInternal;
        }
        mReplaceTextures.erase(it);
    }
    state.pReplacement = nullptr;
}

static void ScanReplaceFolder()
{
    mReplaceFiles.clear();
    sFailedReplacements.clear();

    std::error_code ec;
    if (!std::filesystem::is_directory(pathReplace, ec))
        return;

    for (auto& entry : std::filesystem::recursive_directory_iterator(pathReplace, ec))
    {
        if (!entry.is_regular_file() || _wcsicmp(entry.path().extension().c_str(), L".dds") != 0)
            continue;

        auto stem = entry.path().stem().wstring();
        if (stem.size() < 16)
            continue;

        uint64_t hash = 0;
        bool bValid = true;
        for (auto c : stem.substr(stem.size() - 16))
        {
            hash <<= 4;
            if (c >= L'0' && c <= L'9') hash |= c - L'0';
            else if (c >= L'a' && c <= L'f') hash |= c - L'a' + 10;
            else if (c >= L'A' && c <= L'F') hash |= c - L'A' + 10;
            else { bValid = false; break; }
        }
        if (bValid)
            mReplaceFiles[hash] = entry.path();
    }

    // aliases.txt: "<hash> <hash>" per line, the first drawn with the second's file. The game
    // sometimes uploads a texture from a lower mip, which hashes differently.
    size_t nAliases = 0;
    std::ifstream aliases(pathReplace / L"aliases.txt");
    for (std::string line; std::getline(aliases, line);)
    {
        uint64_t nAlias = 0, nTarget = 0;
        if (std::sscanf(line.c_str(), "%llx %llx", &nAlias, &nTarget) != 2)
            continue;
        auto it = mReplaceFiles.find(nTarget);
        if (it != mReplaceFiles.end() && !mReplaceFiles.contains(nAlias))
        {
            mReplaceFiles[nAlias] = it->second;
            ++nAliases;
        }
    }

    LogInfo("TexturePack: {} replacement textures found, {} aliases", mReplaceFiles.size() - nAliases, nAliases);

    mVariantFiles.clear();
    for (const auto& set : aVariantSets)
    {
        for (auto& entry : std::filesystem::directory_iterator(pathTextures / set.szFolder, ec))
        {
            if (!entry.is_regular_file() || _wcsicmp(entry.path().extension().c_str(), L".dds") != 0)
                continue;
            const auto stem = entry.path().stem().wstring();
            if (stem.size() < 16)
                continue;
            uint64_t hash = 0;
            if (std::swscanf(stem.c_str() + stem.size() - 16, L"%16llx", &hash) == 1)
                mVariantFiles[hash ^ set.nSalt] = entry.path();
        }
    }
    if (!mVariantFiles.empty())
        LogInfo("TexturePack: {} prompt and crosshair variant textures found", mVariantFiles.size());
}

// Which file the original with this hash should be drawn with right now, keyed as
// mReplaceTextures keys it; 0 for none.
static uint64_t ReplacementKey(uint64_t hash, const std::filesystem::path*& pPath)
{
    if (!mVariantFiles.empty())
    {
        for (const auto& set : aVariantSets)
        {
            auto it = mVariantFiles.find(hash ^ set.nSalt);
            if (it != mVariantFiles.end() && set.Active())
            {
                pPath = &it->second;
                return it->first;
            }
        }
    }
    auto it = mReplaceFiles.find(hash);
    if (it != mReplaceFiles.end())
    {
        pPath = &it->second;
        return hash;
    }
    return 0;
}

// Hashes level 0 of a texture the game owns, dumping it on the way if asked. False if the texture
// is not one this module handles.
static bool Identify(void* pTexture, TexState& state, uint64_t& hash)
{
    SurfaceDesc8 desc{};
    if (FAILED(VCall<HRESULT>(pTexture, nTexGetLevelDesc, 0u, &desc)))
        return false;

    if (desc.Pool == D3DPOOL_DEFAULT || (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC)))
        return false;

    const auto* pInfo = GetFormatInfo(desc.Format);
    if (!pInfo)
        return false;

    // The FMV texture and anything that large is a frame buffer, not art.
    if (desc.Width > 2048 || desc.Height > 2048)
        return false;

    uint32_t nRowBytes, nRows;
    RowLayout(*pInfo, desc.Width, desc.Height, nRowBytes, nRows);

    LockedRect rect{};
    if (FAILED(VCall<HRESULT>(pTexture, nTexLockRect, 0u, &rect, static_cast<const RECT*>(nullptr), D3DLOCK_READONLY)))
        return false;

    uint64_t h = (uint64_t(desc.Width) << 40) ^ (uint64_t(desc.Height) << 20) ^ desc.Format;
    for (uint32_t y = 0; y < nRows; ++y)
        h = HashBytes(h, static_cast<const uint8_t*>(rect.pBits) + size_t(y) * rect.Pitch, nRowBytes);
    hash = Finalise(h);

    // Only the copy happens here; the file is written on the dump thread, so a new texture
    // costs the render thread a memcpy rather than a disk write.
    if (bDump && sDumped.insert(hash).second)
    {
        DumpJob job;
        job.path = pathDump / std::format(L"{}x{}_{}_{:016x}.dds", desc.Width, desc.Height,
            std::wstring(pInfo->szName, pInfo->szName + std::strlen(pInfo->szName)), hash);
        job.desc = desc;
        job.pInfo = pInfo;
        job.nRowBytes = nRowBytes;
        job.data.resize(size_t(nRowBytes) * nRows);
        for (uint32_t y = 0; y < nRows; ++y)
            std::memcpy(job.data.data() + size_t(y) * nRowBytes, static_cast<const uint8_t*>(rect.pBits) + size_t(y) * rect.Pitch, nRowBytes);
        QueueDump(std::move(job));
    }

    VCall<HRESULT>(pTexture, nTexUnlockRect, 0u);

    return true;
}

// Called with mtx held. Uploads are spread out: at most a few new replacements per 16 ms, so a
// room full of new textures fills in over a few frames instead of stalling one.
static void ResolvePending(void* pDevice, TexState& state)
{
    const auto hash = state.nReplaceHash;

    auto itTex = mReplaceTextures.find(hash);
    if (itTex == mReplaceTextures.end())
    {
        auto itLoad = mPendingLoads.find(hash);
        if (itLoad == mPendingLoads.end())
        {
            state.bPending = false;
            return;
        }

        const auto nStatus = itLoad->second->nStatus.load();
        if (nStatus == 0)
            return;

        if (nStatus == 1)
        {
            static LARGE_INTEGER windowStart{};
            static int nInWindow = 0;
            LARGE_INTEGER now, freq;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&freq);
            if (now.QuadPart - windowStart.QuadPart > freq.QuadPart / 60)
            {
                windowStart = now;
                nInWindow = 0;
            }
            if (nInWindow >= 4)
                return;
            ++nInWindow;
        }

        LARGE_INTEGER t0, t1, freq;
        QueryPerformanceCounter(&t0);
        void* pNew = nStatus == 1 ? LoadReplacement(pDevice, itLoad->second->path, itLoad->second->data) : nullptr;
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&freq);
        const double fMs = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart);
        static double fWorstMs = 1.0;
        if (fMs > fWorstMs)
        {
            fWorstMs = fMs;
            LogInfo("TexturePack: slowest replacement upload so far {:.2f} ms ({})", fMs, itLoad->second->path.filename().string());
        }
        mPendingLoads.erase(itLoad);
        if (!pNew)
        {
            sFailedReplacements.insert(hash);
            state.bPending = false;
            return;
        }
        itTex = mReplaceTextures.emplace(hash, Replacement{ pNew, 0 }).first;
    }

    ++itTex->second.nUsers;
    state.pReplacement = itTex->second.pTexture;
    state.bPending = false;
}

static HRESULT __stdcall SetTexture(void* pDevice, uint32_t nStage, void* pTexture)
{
    if (!pTexture || bInternal || (!bDump && !bReplace))
        return shSetTexture.stdcall<HRESULT>(pDevice, nStage, pTexture);

    void* pBind = pTexture;
    {
        std::lock_guard lock(mtx);
        bInternal = true;

        if (pDevice != pReplaceDevice)
        {
            DropReplacements();
            pReplaceDevice = pDevice;
        }

        if (bRescanPending.exchange(false))
            Rescan();

        auto& state = mTextures[pTexture];
        if (!state.bIgnored && !state.bKnown)
        {
            uint64_t hash = 0;
            Unuse(state);
            LARGE_INTEGER t0, t1, freq;
            QueryPerformanceCounter(&t0);
            const bool bIdentified = VCall<uint32_t>(pTexture, nTexGetType) == D3DRTYPE_TEXTURE && Identify(pTexture, state, hash);
            QueryPerformanceCounter(&t1);
            QueryPerformanceFrequency(&freq);
            const double fMs = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart);
            static double fWorstMs = 1.0;
            if (fMs > fWorstMs)
            {
                fWorstMs = fMs;
                LogInfo("TexturePack: slowest texture lookup so far {:.2f} ms", fMs);
            }
            if (!bIdentified)
            {
                state.bIgnored = true;
            }
            else
            {
                state.bKnown = true;
                state.nBaseHash = hash;
                state.nReplaceHash = 0;
            }
        }

        // Chosen every bind, not once: a prompt texture swaps with the input device.
        if (bReplace && state.bKnown && !state.bIgnored)
        {
            const std::filesystem::path* pPath = nullptr;
            auto nKey = ReplacementKey(state.nBaseHash, pPath);
            if (nKey && sFailedReplacements.contains(nKey))
                nKey = 0;
            if (nKey != state.nReplaceHash || (!nKey && state.pReplacement))
            {
                Unuse(state);
                state.nReplaceHash = nKey;
                if (nKey)
                {
                    state.bPending = true;
                    if (!mReplaceTextures.contains(nKey) && !mPendingLoads.contains(nKey))
                    {
                        auto load = std::make_shared<PendingLoad>();
                        load->path = *pPath;
                        mPendingLoads.emplace(nKey, load);
                        QueueLoad(load);
                    }
                }
            }
        }

        if (state.bPending)
            ResolvePending(pDevice, state);

        if (bReplace && state.pReplacement)
            pBind = state.pReplacement;

        bInternal = false;
    }

    return shSetTexture.stdcall<HRESULT>(pDevice, nStage, pBind);
}

static HRESULT __stdcall LockRect(void* pTexture, uint32_t nLevel, LockedRect* pRect, const RECT* pArea, uint32_t nFlags)
{
    if (!bInternal && nLevel == 0 && !(nFlags & D3DLOCK_READONLY))
    {
        std::lock_guard lock(mtx);
        auto it = mTextures.find(pTexture);
        if (it != mTextures.end())
        {
            // Anything the game keeps rewriting (scrolling, procedural, video) is left alone.
            if (++it->second.nWrites > 4)
                it->second.bIgnored = true;
            it->second.bKnown = false;
            Unuse(it->second);
        }
        else
        {
            mTextures[pTexture].nWrites = 1;
        }
    }

    return shLockRect.stdcall<HRESULT>(pTexture, nLevel, pRect, pArea, nFlags);
}

static ULONG __stdcall Release(void* pObject)
{
    const auto nRefs = shRelease.stdcall<ULONG>(pObject);
    if (nRefs == 0 && !bInternal)
    {
        std::lock_guard lock(mtx);
        auto it = mTextures.find(pObject);
        if (it != mTextures.end())
        {
            Unuse(it->second);
            mTextures.erase(it);
        }
    }
    return nRefs;
}

static void HookDevice()
{
    auto pDevice = GetD3DDevice();
    if (!pDevice)
        return;

    auto pfnSetTexture = (*reinterpret_cast<void***>(pDevice))[nDevSetTexture];
    if (pfnSetTexture != pHookedSetTexture)
    {
        shSetTexture = {};
        shSetTexture = safetyhook::create_inline(pfnSetTexture, SetTexture);
        pHookedSetTexture = shSetTexture ? pfnSetTexture : nullptr;
        if (!shSetTexture)
            LogWarn("TexturePack: could not hook SetTexture");
    }

    // The texture methods come off a throwaway texture.
    void* pProbe = nullptr;
    bInternal = true;
    const auto hr = VCall<HRESULT>(pDevice, nDevCreateTexture, 1u, 1u, 1u, 0u, FMT_A8R8G8B8, D3DPOOL_MANAGED, &pProbe);
    bInternal = false;
    if (FAILED(hr) || !pProbe)
    {
        LogWarn("TexturePack: probe texture failed, texture pack is off");
        return;
    }

    auto pVtbl = *reinterpret_cast<void***>(pProbe);
    if (pVtbl[nTexLockRect] != pHookedLockRect)
    {
        shLockRect = {};
        shRelease = {};
        shLockRect = safetyhook::create_inline(pVtbl[nTexLockRect], LockRect);
        shRelease = safetyhook::create_inline(pVtbl[nTexRelease], Release);
        pHookedLockRect = shLockRect ? pVtbl[nTexLockRect] : nullptr;
        if (!shLockRect || !shRelease)
            LogWarn("TexturePack: could not hook the texture methods");
    }

    bInternal = true;
    VCall<ULONG>(pProbe, nTexRelease);
    bInternal = false;
}


// The ini watcher runs on its own thread, so it only flags the change. The rescan and the release
// of old replacements happen on the render thread, at the next bind.
static void ApplySettings()
{
    const bool bNewDump = MongooseFixSettings.GetInt(PREF_TEXTUREDUMP) != 0;
    const bool bNewReplace = MongooseFixSettings.GetInt(PREF_TEXTUREREPLACE) != 0;

    std::error_code ec;
    if (bNewDump)
        std::filesystem::create_directories(pathDump, ec);

    bDump = bNewDump;
    bReplace = bNewReplace;
    bRescanPending = true;
}

// Called with mtx held, on the render thread.
static void Rescan()
{
    DropReplacements();
    ScanReplaceFolder();
    for (auto& [p, state] : mTextures)
        state.bKnown = false;
}

class TexturePack
{
public:
    TexturePack()
    {
        MongooseFix::onInitEvent() += []()
        {
            auto root = GetExeModulePath() / L"textures";
            pathDump = root / L"dump";
            pathReplace = root / L"replace";
            pathTextures = root;
            ApplySettings();
        };

        onDeviceResetEvent() += []() { HookDevice(); };
        MongooseFix::onIniFileChange() += []() { ApplySettings(); };
    }
} TexturePack;
