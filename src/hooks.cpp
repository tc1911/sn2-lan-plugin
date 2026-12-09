#include "hooks.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

#include "eos_abi.h"
#include "log.h"
#include "tunnel.h"

namespace sn2lan {

namespace {

constexpr const wchar_t* kEosModuleName = L"EOSSDK-Win64-Shipping.dll";
constexpr int32_t kSocketIdApiVersion = 1;
constexpr int32_t kStringViewLenOffset = 8;
constexpr int32_t kTravelAbsolute = 0;

const Sn2Api* g_api = nullptr;
std::atomic<Tunnel*> g_tunnel{nullptr};
std::mutex g_installMutex;
std::atomic<bool> g_hooksCreated{false};

// Manual join requested from the console.
std::mutex g_joinMutex;
std::string g_joinTarget;
std::atomic<bool> g_joinRequested{false};

EosApi g_apiEos;
PFN_EOS_P2P_SendPacket g_originalSendPacket = nullptr;
PFN_EOS_P2P_ReceivePacket g_originalReceivePacket = nullptr;
PFN_EOS_P2P_GetNextReceivedPacketSize g_originalGetNextReceivedPacketSize = nullptr;

// --- engine net driver substitution ------------------------------------
using VoiceChatTickFn = void (*)(void* self, float deltaSeconds);
using StaticLoadClassFn = void* (*)(void* baseClass, void* outer, const void* className,
                                    const void* filename, uint32_t loadFlags, void* sandbox);
using ClassGetterFn = void* (*)();
using WorldTickFn = void (*)(void* world, int32_t tickType, float deltaSeconds);
using SetClientTravelFn = void (*)(void* engine, void* world, const wchar_t* url, int32_t travelType);
using ListenFn = bool (*)(void* world, void* url);
using GetNetModeFn = int (*)(void* world);

StaticLoadClassFn g_originalStaticLoadClass = nullptr;
void* g_staticLoadClassTarget = nullptr;
VoiceChatTickFn g_originalVoiceChatTick = nullptr;
void* g_voiceChatTickTarget = nullptr;
ClassGetterFn g_unetDriverClassGetter = nullptr;
ClassGetterFn g_ipNetDriverClassGetter = nullptr;
SetClientTravelFn g_setClientTravel = nullptr;
void** g_engineSlot = nullptr;

std::atomic<void*> g_unetDriverClass{nullptr};
std::atomic<bool> g_loggedRequestedDriverClass{false};

// --- client join -------------------------------------------------------
WorldTickFn g_originalWorldTick = nullptr;
void* g_worldTickTarget = nullptr;
ListenFn g_originalListen = nullptr;
void* g_listenTarget = nullptr;
std::atomic<bool> g_loggedListen{false};
GetNetModeFn g_getNetMode = nullptr;
std::atomic<int> g_lastNetMode{-1};
std::atomic<bool> g_connectIssued{false};
std::chrono::steady_clock::time_point g_hooksInstalledAt{};

// EOS ids are interned by the SDK; cache the mapping so pointer identity stays
// stable and FromString is not called per packet.
std::mutex g_puidCacheMutex;
std::unordered_map<std::string, EOS_ProductUserId> g_puidCache;

std::atomic<uint64_t> g_directSends{0};
std::atomic<uint64_t> g_fallbackSends{0};
std::atomic<uint64_t> g_directReceives{0};

std::wstring exeDirectory() {
    wchar_t path[MAX_PATH] = {0};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) {
        return {};
    }
    std::wstring exe(path);
    const size_t slash = exe.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : exe.substr(0, slash);
}

HMODULE loadFromPath(const std::wstring& path) {
    wchar_t full[MAX_PATH] = {0};
    if (GetFullPathNameW(path.c_str(), MAX_PATH, full, nullptr) == 0) {
        return nullptr;
    }
    return LoadLibraryW(full);
}

bool insideImage(void* address) {
    HMODULE exe = GetModuleHandleW(nullptr);
    if (exe == nullptr || address == nullptr) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(exe);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const auto target = reinterpret_cast<uintptr_t>(address);
    return target >= base && target < base + nt->OptionalHeader.SizeOfImage;
}

bool prologueMatches(void* target, const unsigned char* expected, size_t length) {
    if (target == nullptr) {
        return false;
    }
    return std::memcmp(target, expected, length) == 0;
}

bool installHook(const char* name, void* target, void* detour, void** original) {
    if (g_api == nullptr || g_api->hook_install == nullptr) {
        SN2_LOG_ERROR("hook_install is unavailable");
        return false;
    }
    if (target == nullptr) {
        SN2_LOG_ERROR("cannot hook %s: symbol not in the loader table", name);
        return false;
    }
    if (!insideImage(target)) {
        SN2_LOG_ERROR("cannot hook %s: target outside the game image", name);
        return false;
    }
    const int result = g_api->hook_install(name, target, detour, original);
    if (result != 0) {
        SN2_LOG_ERROR("hook_install(%s) failed (code %d)", name, result);
        return false;
    }
    return true;
}

HMODULE ensureEosModule() {
    HMODULE module = GetModuleHandleW(kEosModuleName);
    if (module != nullptr) {
        return module;
    }
    const std::wstring exeDir = exeDirectory();
    if (!exeDir.empty()) {
        const std::wstring enginePath =
            exeDir + L"\\..\\..\\..\\Engine\\Binaries\\Win64\\" + kEosModuleName;
        module = loadFromPath(enginePath);
        if (module != nullptr) {
            return module;
        }
    }
    return LoadLibraryW(kEosModuleName);
}

bool puidToString(EOS_ProductUserId id, char out[40]) {
    if (id == nullptr || g_apiEos.puidToString == nullptr) {
        return false;
    }
    int32_t length = 40;
    std::memset(out, 0, 40);
    if (g_apiEos.puidToString(id, out, &length) != kEosSuccess) {
        return false;
    }
    out[39] = '\0';
    return isValidPuid(out);
}

EOS_ProductUserId puidFromStringCached(const std::string& id) {
    {
        std::lock_guard<std::mutex> lock(g_puidCacheMutex);
        const auto it = g_puidCache.find(id);
        if (it != g_puidCache.end()) {
            return it->second;
        }
    }
    if (g_apiEos.puidFromString == nullptr) {
        return nullptr;
    }
    EOS_ProductUserId handle = g_apiEos.puidFromString(id.c_str());
    if (handle != nullptr) {
        std::lock_guard<std::mutex> lock(g_puidCacheMutex);
        g_puidCache.emplace(id, handle);
    }
    return handle;
}

const char* modifierKey(int32_t value) {
    switch (value) {
        case 0:
            return "unreliable-unordered";
        case 1:
            return "reliable-unordered";
        case 2:
            return "reliable-ordered";
        default:
            return "unknown";
    }
}

EOS_EResult detourSendPacket(EOS_HP2P handle, const EOS_P2P_SendPacketOptions* options) {
    Tunnel* tunnel = g_tunnel.load(std::memory_order_relaxed);
    if (tunnel == nullptr || !tunnel->running() || options == nullptr || options->SocketId == nullptr) {
        return g_originalSendPacket(handle, options);
    }
    if (!tunnel->handlesSocket(options->SocketId->SocketName)) {
        return g_originalSendPacket(handle, options);
    }

    char local[40] = {0};
    char remote[40] = {0};
    if (!puidToString(options->LocalUserId, local) || !puidToString(options->RemoteUserId, remote)) {
        return g_originalSendPacket(handle, options);
    }

    const bool direct = tunnel->recentlySeen(remote);
    const bool sent = tunnel->send(local, remote, options->Channel, options->Data, options->DataLengthBytes);
    if (sent && (direct || !tunnel->passthroughUntilSeen())) {
        const uint64_t count = g_directSends.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1 || count % 5000 == 0) {
            SN2_LOG_DEBUG("tunnel send #%llu -> %s channel=%u bytes=%u reliability=%s", count, remote,
                          options->Channel, options->DataLengthBytes, modifierKey(options->Reliability));
        }
        return kEosSuccess;
    }

    const uint64_t count = g_fallbackSends.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count == 1 || count % 5000 == 0) {
        SN2_LOG_DEBUG("EOS fallback send #%llu -> %s (direct=%d sent=%d)", count, remote, direct ? 1 : 0,
                      sent ? 1 : 0);
    }
    return g_originalSendPacket(handle, options);
}

bool firstSocketName(const std::string& list, std::string* out) {
    const size_t comma = list.find(',');
    std::string name = comma == std::string::npos ? list : list.substr(0, comma);
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
        name.pop_back();
    }
    if (name.empty() || name == "*") {
        return false;
    }
    *out = name;
    return true;
}

EOS_EResult detourGetNextReceivedPacketSize(EOS_HP2P handle,
                                            const EOS_P2P_GetNextReceivedPacketSizeOptions* options,
                                            uint32_t* outSize) {
    Tunnel* tunnel = g_tunnel.load(std::memory_order_relaxed);
    if (tunnel != nullptr && tunnel->running() && outSize != nullptr) {
        const uint8_t* channel = options != nullptr ? options->RequestedChannel : nullptr;
        uint32_t size = 0;
        if (tunnel->peek(&size, channel)) {
            *outSize = size;
            return kEosSuccess;
        }
    }
    return g_originalGetNextReceivedPacketSize(handle, options, outSize);
}

EOS_EResult detourReceivePacket(EOS_HP2P handle, const EOS_P2P_ReceivePacketOptions* options,
                                EOS_ProductUserId* outPeerId, EOS_P2P_SocketId* outSocketId,
                                uint8_t* outChannel, void* outData, uint32_t* outBytesWritten) {
    Tunnel* tunnel = g_tunnel.load(std::memory_order_relaxed);
    if (tunnel != nullptr && tunnel->running() && options != nullptr && outPeerId != nullptr) {
        const uint8_t* channel = options->RequestedChannel;
        for (int attempt = 0; attempt < 32; ++attempt) {
            uint32_t size = 0;
            if (!tunnel->peek(&size, channel)) {
                break;
            }

            std::string puid;
            uint8_t packetChannel = 0;
            uint32_t written = 0;
            if (size > options->MaxDataSizeBytes) {
                tunnel->pop(channel, &puid, &packetChannel, nullptr, 0, nullptr);
                SN2_LOG_WARN("dropping %u byte tunnelled packet, game buffer is %u bytes", size,
                             options->MaxDataSizeBytes);
                continue;
            }
            if (!tunnel->pop(channel, &puid, &packetChannel, outData, options->MaxDataSizeBytes, &written)) {
                break;
            }

            EOS_ProductUserId peer = puidFromStringCached(puid);
            if (peer == nullptr) {
                SN2_LOG_WARN("cannot reconstruct EOS user id for %s, dropping tunnelled packet", puid.c_str());
                continue;
            }

            *outPeerId = peer;
            if (outSocketId != nullptr) {
                std::string name;
                if (!firstSocketName(tunnel->socketName(), &name)) {
                    name = "GameNetDriver";
                }
                outSocketId->ApiVersion = kSocketIdApiVersion;
                std::memset(outSocketId->SocketName, 0, sizeof(outSocketId->SocketName));
                std::memcpy(outSocketId->SocketName, name.data(),
                            std::min(name.size(), sizeof(outSocketId->SocketName) - 1));
            }
            if (outChannel != nullptr) {
                *outChannel = packetChannel;
            }
            if (outBytesWritten != nullptr) {
                *outBytesWritten = written;
            }

            const uint64_t count = g_directReceives.fetch_add(1, std::memory_order_relaxed) + 1;
            if (count == 1 || count % 5000 == 0) {
                SN2_LOG_DEBUG("tunnel receive #%llu <- %s channel=%u bytes=%u", count, puid.c_str(),
                              packetChannel, written);
            }
            return kEosSuccess;
        }
    }

    return g_originalReceivePacket(handle, options, outPeerId, outSocketId, outChannel, outData,
                                   outBytesWritten);
}

bool containsNoCase(const wchar_t* text, int32_t len, const wchar_t* needle) {
    if (text == nullptr || len <= 0) {
        return false;
    }
    const int32_t needleLen = static_cast<int32_t>(wcslen(needle));
    if (needleLen <= 0 || needleLen > len) {
        return false;
    }
    for (int32_t i = 0; i + needleLen <= len; ++i) {
        int32_t j = 0;
        for (; j < needleLen; ++j) {
            wchar_t a = text[i + j];
            wchar_t b = needle[j];
            if (a >= L'A' && a <= L'Z') {
                a = static_cast<wchar_t>(a - L'A' + L'a');
            }
            if (b >= L'A' && b <= L'Z') {
                b = static_cast<wchar_t>(b - L'A' + L'a');
            }
            if (a != b) {
                break;
            }
        }
        if (j == needleLen) {
            return true;
        }
    }
    return false;
}

uint64_t localSteamUserId() {
    static std::atomic<uint64_t> cached{0};
    if (cached.load() != 0) {
        return cached.load();
    }
    HMODULE steam = GetModuleHandleW(L"steam_api64.dll");
    if (steam == nullptr) {
        wchar_t exePath[MAX_PATH] = {0};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) {
            return 0;
        }
        const std::filesystem::path path =
            std::filesystem::path(exePath).parent_path().parent_path().parent_path() /
            L"Engine/Binaries/ThirdParty/Steamworks/Steamv161/Win64/steam_api64.dll";
        steam = LoadLibraryW(path.c_str());
    }
    if (steam == nullptr) {
        return 0;
    }
    using GetUserFn = void* (*)();
    const char* versions[] = {"SteamAPI_SteamUser_v023", "SteamAPI_SteamUser_v022",
                              "SteamAPI_SteamUser_v021"};
    void* user = nullptr;
    for (const char* version : versions) {
        auto get = reinterpret_cast<GetUserFn>(GetProcAddress(steam, version));
        if (get != nullptr && (user = get()) != nullptr) {
            break;
        }
    }
    auto getSteamId =
        reinterpret_cast<uint64_t (*)(void*)>(GetProcAddress(steam, "SteamAPI_ISteamUser_GetSteamID"));
    if (user == nullptr || getSteamId == nullptr) {
        return 0;
    }
    const uint64_t id = getSteamId(user);
    cached.store(id);
    SN2_LOG_INFO("steam user id: %llu", static_cast<unsigned long long>(id));
    return id;
}

void* detourStaticLoadClass(void* baseClass, void* outer, const void* className, const void* filename,
                            uint32_t loadFlags, void* sandbox) {
    StaticLoadClassFn original = g_originalStaticLoadClass;
    if (original == nullptr) {
        return nullptr;
    }

    Tunnel* tunnel = g_tunnel.load(std::memory_order_relaxed);
    if (tunnel == nullptr || !tunnel->forceIpDriver() || className == nullptr) {
        return original(baseClass, outer, className, filename, loadFlags, sandbox);
    }
    if (g_unetDriverClassGetter == nullptr || g_ipNetDriverClassGetter == nullptr) {
        return original(baseClass, outer, className, filename, loadFlags, sandbox);
    }

    void* unetClass = g_unetDriverClass.load(std::memory_order_acquire);
    if (unetClass == nullptr) {
        unetClass = g_unetDriverClassGetter();
        g_unetDriverClass.store(unetClass, std::memory_order_release);
    }
    if (unetClass != nullptr && baseClass != unetClass) {
        return original(baseClass, outer, className, filename, loadFlags, sandbox);
    }

    const auto* view = reinterpret_cast<const uint8_t*>(className);
    const wchar_t* name = *reinterpret_cast<const wchar_t* const*>(view);
    const int32_t nameLen = *reinterpret_cast<const int32_t*>(view + kStringViewLenOffset);
    if (!g_loggedRequestedDriverClass.exchange(true)) {
        SN2_LOG_INFO("StaticLoadClass: game requested net driver class %.*ls", static_cast<int>(nameLen), name);
    }
    if (!containsNoCase(name, nameLen, L"eos")) {
        return original(baseClass, outer, className, filename, loadFlags, sandbox);
    }

    void* cls = g_ipNetDriverClassGetter();
    if (cls == nullptr) {
        SN2_LOG_ERROR("StaticLoadClass: UIpNetDriver::StaticClass() returned null");
        return original(baseClass, outer, className, filename, loadFlags, sandbox);
    }

    SN2_LOG_INFO("StaticLoadClass: substituted UIpNetDriver for %.*ls", static_cast<int>(nameLen), name);
    tunnel->setHostReady(true);
    return cls;
}

// The game prints its own login string once EOS login completes:
//   GetGameLoginOptions returning '?SonarPlayerId=...?PlatformUserId=...'
// Reusing it gives each account its real identity without calling into game
// code whose lifetime we do not control.
std::wstring gameLoginOptions() {
    static std::wstring cached;
    if (!cached.empty()) {
        return cached;
    }

    const std::wstring exeDir = exeDirectory();
    if (exeDir.empty()) {
        return {};
    }
    const std::filesystem::path logPath = std::filesystem::path(exeDir) / L".." / L".." / L".." /
                                          L"Saved" / L"Logs" / L"Subnautica2.log";
    std::ifstream file(logPath, std::ios::in | std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return {};
    }
    const std::streamoff size = file.tellg();
    const std::streamoff window = 512 * 1024;
    const std::streamoff start = size > window ? size - window : 0;
    file.seekg(start, std::ios::beg);
    std::string content(static_cast<size_t>(size - start), '\0');
    file.read(content.data(), static_cast<std::streamsize>(content.size()));

    const std::string marker = "GetGameLoginOptions returning '";
    const size_t markerPos = content.rfind(marker);
    if (markerPos == std::string::npos) {
        return {};
    }
    const size_t valueStart = markerPos + marker.size();
    const size_t valueEnd = content.find('\'', valueStart);
    if (valueEnd == std::string::npos || valueEnd == valueStart) {
        return {};
    }
    const std::string value = content.substr(valueStart, valueEnd - valueStart);
    if (value[0] != '?' || value.find("SonarPlayerId") == std::string::npos) {
        return {};
    }
    cached.assign(value.begin(), value.end());
    SN2_LOG_INFO("game login options: %s", value.c_str());
    return cached;
}

void detourVoiceChatTick(void* self, float deltaSeconds) {
    Tunnel* tunnel = g_tunnel.load(std::memory_order_relaxed);
    if (tunnel != nullptr && tunnel->forceIpDriver()) {
        return;  // no EOS voice session exists in IP mode; ticking it faults
    }
    if (g_originalVoiceChatTick != nullptr) {
        g_originalVoiceChatTick(self, deltaSeconds);
    }
}

bool detourListen(void* world, void* url) {
    const bool ok = g_originalListen != nullptr && g_originalListen(world, url);
    if (ok) {
        Tunnel* tunnel = g_tunnel.load(std::memory_order_relaxed);
        if (tunnel != nullptr) {
            tunnel->setHostReady(true);
        }
        if (!g_loggedListen.exchange(true)) {
            SN2_LOG_INFO("host: world is listening (room open)");
        }
    }
    return ok;
}

void detourWorldTick(void* world, int32_t tickType, float deltaSeconds) {
    if (g_originalWorldTick != nullptr) {
        g_originalWorldTick(world, tickType, deltaSeconds);
    }
    static std::atomic<bool> loggedTick{false};
    if (!loggedTick.exchange(true)) {
        SN2_LOG_INFO("world tick observed (world=%p)", world);
    }

    Tunnel* tunnel = g_tunnel.load(std::memory_order_relaxed);
    if (tunnel == nullptr || world == nullptr) {
        return;
    }

    // A hosted world reports listen/dedicated mode. This catches hosting even
    // when the engine never goes through StaticLoadClass or UWorld::Listen.
    if (g_getNetMode != nullptr) {
        const int mode = g_getNetMode(world);
        if (mode != g_lastNetMode.exchange(mode)) {
            SN2_LOG_INFO("world net mode = %d", mode);
        }
        static std::chrono::steady_clock::time_point notListeningSince{};
        if (mode == 1 || mode == 2) {  // dedicated / listen server
            notListeningSince = {};
            tunnel->setHostReady(true);
        } else if (mode == 0) {
            // Level transitions briefly drop to standalone; only close the
            // room after it stays that way.
            const auto now = std::chrono::steady_clock::now();
            if (notListeningSince.time_since_epoch().count() == 0) {
                notListeningSince = now;
            } else if (now - notListeningSince > std::chrono::seconds(5) &&
                       tunnel->hostReady()) {
                tunnel->setHostReady(false);
                SN2_LOG_INFO("host: world stopped listening (room closed)");
            }
        }
    }

    if (tunnel->isHost()) {
        return;
    }

    std::string target;
    if (g_joinRequested.exchange(false)) {
        std::lock_guard<std::mutex> lock(g_joinMutex);
        target = g_joinTarget;
    }
    const bool manual = !target.empty();
    if (!manual) {
        if (g_connectIssued.load(std::memory_order_relaxed) || tunnel->autoConnect().empty() ||
            (!tunnel->forceIpDriver() && !tunnel->hostReady())) {
            return;
        }
        if (std::chrono::steady_clock::now() - g_hooksInstalledAt <
            std::chrono::seconds(tunnel->autoConnectDelaySec())) {
            return;
        }
        target = tunnel->autoConnect();
    }

    if (g_engineSlot == nullptr) {
        return;
    }
    void* engine = *g_engineSlot;
    if (engine == nullptr) {
        return;
    }

    std::string options = tunnel->loginOptions();
    if (options.empty()) {
        const std::wstring gameOptions = gameLoginOptions();
        if (!gameOptions.empty()) {
            options.assign(gameOptions.begin(), gameOptions.end());
        }
    }
    if (options.empty() && !manual) {
        static std::chrono::steady_clock::time_point readySince{};
        static std::chrono::steady_clock::time_point lastNotice{};
        const auto now = std::chrono::steady_clock::now();
        if (readySince.time_since_epoch().count() == 0) {
            readySince = now;
            SN2_LOG_INFO("auto_connect: waiting for the account login string before joining");
        }
        if (now - readySince < std::chrono::seconds(45)) {
            if (now - lastNotice > std::chrono::seconds(15)) {
                lastNotice = now;
                SN2_LOG_INFO("auto_connect: still waiting for account login (%llds)",
                             static_cast<long long>(
                                 std::chrono::duration_cast<std::chrono::seconds>(now - readySince).count()));
            }
            return;
        }
        SN2_LOG_WARN("auto_connect: no account login string after 45s, falling back to the Steam id");
    }
    if (options.empty()) {
        const uint64_t steamId = localSteamUserId();
        if (steamId != 0) {
            options = "?PlatformUserId=" + std::to_string(steamId) + "?PlatformProvider=STEAM";
        }
    }

    std::string url = target;
    url += options;
    std::wstring wide(url.begin(), url.end());

    if (!manual && g_connectIssued.exchange(true)) {
        return;
    }
    g_connectIssued.store(true);
    if (g_setClientTravel == nullptr) {
        SN2_LOG_ERROR("SetClientTravel is not available");
        return;
    }
    SN2_LOG_INFO("%s: ClientTravel to %ls (world=%p engine=%p)", manual ? "manual join" : "auto_connect",
                 wide.c_str(), world, engine);
    g_setClientTravel(engine, world, wide.c_str(), kTravelAbsolute);
}

}  // namespace

bool hooksInstalled() {
    return g_hooksCreated.load();
}

bool hooksInstall(const Sn2Api* api, Tunnel* tunnel) {
    std::lock_guard<std::mutex> lock(g_installMutex);
    if (g_hooksCreated.load()) {
        g_tunnel.store(tunnel);
        return true;
    }
    if (api == nullptr || api->hook_install == nullptr || tunnel == nullptr) {
        return false;
    }
    g_api = api;

    static constexpr unsigned char kStaticLoadClassPrologue[10] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10};
    static constexpr unsigned char kWorldTickPrologue[13] = {
        0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41};
    static constexpr unsigned char kVoiceTickPrologue[13] = {
        0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x48, 0x8B, 0xEC, 0x48, 0x83};
    static constexpr unsigned char kListenPrologue[13] = {
        0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC};

    void* staticLoadClass = api->resolve_symbol("StaticLoadClass");
    void* voiceTick = api->resolve_symbol("UUWEVoiceChatWorldSubsystem::Tick");
    void* worldTick = api->resolve_symbol("UWorld::Tick");
    void* listen = api->resolve_symbol("UWorld::Listen");
    g_getNetMode = reinterpret_cast<GetNetModeFn>(api->resolve_symbol("UWorld::InternalGetNetMode"));
    g_unetDriverClassGetter = reinterpret_cast<ClassGetterFn>(api->resolve_symbol("UNetDriver::StaticClass"));
    g_ipNetDriverClassGetter = reinterpret_cast<ClassGetterFn>(api->resolve_symbol("UIpNetDriver::StaticClass"));
    g_setClientTravel = reinterpret_cast<SetClientTravelFn>(api->resolve_symbol("UEngine::SetClientTravel"));
    g_engineSlot = reinterpret_cast<void**>(api->resolve_symbol("GEngine"));

    const bool ipMode = tunnel->forceIpDriver();
    if (ipMode) {
        if (staticLoadClass == nullptr ||
            !prologueMatches(staticLoadClass, kStaticLoadClassPrologue, sizeof(kStaticLoadClassPrologue))) {
            SN2_LOG_ERROR("unsupported game build: StaticLoadClass prologue mismatch");
            return false;
        }
        if (voiceTick == nullptr ||
            !prologueMatches(voiceTick, kVoiceTickPrologue, sizeof(kVoiceTickPrologue))) {
            SN2_LOG_ERROR("unsupported game build: voice chat tick prologue mismatch");
            return false;
        }
        if (worldTick == nullptr ||
            !prologueMatches(worldTick, kWorldTickPrologue, sizeof(kWorldTickPrologue))) {
            SN2_LOG_ERROR("unsupported game build: UWorld::Tick prologue mismatch");
            return false;
        }
        if (listen == nullptr ||
            !prologueMatches(listen, kListenPrologue, sizeof(kListenPrologue))) {
            SN2_LOG_ERROR("unsupported game build: UWorld::Listen prologue mismatch");
            return false;
        }
        if (g_unetDriverClassGetter == nullptr || g_ipNetDriverClassGetter == nullptr ||
            g_setClientTravel == nullptr || g_engineSlot == nullptr) {
            SN2_LOG_ERROR("required symbols are missing from the loader table");
            return false;
        }
    }

    bool ok = true;
    if (!ipMode) {
        HMODULE eos = ensureEosModule();
        if (eos == nullptr) {
            SN2_LOG_ERROR("EOS SDK module not found; cannot install hooks");
            return false;
        }
        g_apiEos.sendPacket =
            reinterpret_cast<PFN_EOS_P2P_SendPacket>(GetProcAddress(eos, "EOS_P2P_SendPacket"));
        g_apiEos.receivePacket =
            reinterpret_cast<PFN_EOS_P2P_ReceivePacket>(GetProcAddress(eos, "EOS_P2P_ReceivePacket"));
        g_apiEos.getNextReceivedPacketSize = reinterpret_cast<PFN_EOS_P2P_GetNextReceivedPacketSize>(
            GetProcAddress(eos, "EOS_P2P_GetNextReceivedPacketSize"));
        g_apiEos.puidToString = reinterpret_cast<PFN_EOS_ProductUserId_ToString>(
            GetProcAddress(eos, "EOS_ProductUserId_ToString"));
        g_apiEos.puidFromString = reinterpret_cast<PFN_EOS_ProductUserId_FromString>(
            GetProcAddress(eos, "EOS_ProductUserId_FromString"));
        if (g_apiEos.sendPacket == nullptr || g_apiEos.receivePacket == nullptr ||
            g_apiEos.getNextReceivedPacketSize == nullptr || g_apiEos.puidToString == nullptr ||
            g_apiEos.puidFromString == nullptr) {
            SN2_LOG_ERROR("EOS P2P exports missing");
            return false;
        }
        ok = installHook("EOS_P2P_SendPacket", reinterpret_cast<void*>(g_apiEos.sendPacket),
                         reinterpret_cast<void*>(&detourSendPacket),
                         reinterpret_cast<void**>(&g_originalSendPacket)) &&
             ok;
        ok = installHook("EOS_P2P_ReceivePacket", reinterpret_cast<void*>(g_apiEos.receivePacket),
                         reinterpret_cast<void*>(&detourReceivePacket),
                         reinterpret_cast<void**>(&g_originalReceivePacket)) &&
             ok;
        ok = installHook("EOS_P2P_GetNextReceivedPacketSize",
                         reinterpret_cast<void*>(g_apiEos.getNextReceivedPacketSize),
                         reinterpret_cast<void*>(&detourGetNextReceivedPacketSize),
                         reinterpret_cast<void**>(&g_originalGetNextReceivedPacketSize)) &&
             ok;
    } else {
        g_staticLoadClassTarget = staticLoadClass;
        ok = installHook("StaticLoadClass", g_staticLoadClassTarget,
                         reinterpret_cast<void*>(&detourStaticLoadClass),
                         reinterpret_cast<void**>(&g_originalStaticLoadClass)) &&
             ok;
        if (ok) {
            g_voiceChatTickTarget = voiceTick;
            ok = installHook("UUWEVoiceChatWorldSubsystem::Tick", g_voiceChatTickTarget,
                             reinterpret_cast<void*>(&detourVoiceChatTick),
                             reinterpret_cast<void**>(&g_originalVoiceChatTick)) &&
                 ok;
        }
        if (ok) {
            g_listenTarget = listen;
            ok = installHook("UWorld::Listen", g_listenTarget,
                             reinterpret_cast<void*>(&detourListen),
                             reinterpret_cast<void**>(&g_originalListen)) &&
                 ok;
        }
        if (ok && !tunnel->isHost()) {
            g_worldTickTarget = worldTick;
            ok = installHook("UWorld::Tick", g_worldTickTarget,
                             reinterpret_cast<void*>(&detourWorldTick),
                             reinterpret_cast<void**>(&g_originalWorldTick)) &&
                 ok;
        }
    }

    if (!ok) {
        hooksDetach();
        return false;
    }

    g_tunnel.store(tunnel);
    g_hooksInstalledAt = std::chrono::steady_clock::now();
    g_hooksCreated.store(true);
    SN2_LOG_INFO("%s hooks installed via loader", ipMode ? "engine" : "EOS P2P");
    return true;
}

void hooksDetach() {
    std::lock_guard<std::mutex> lock(g_installMutex);
    g_tunnel.store(nullptr);
    if (!g_hooksCreated.exchange(false)) {
        return;
    }
    auto removeHook = [](void* target, void** original) {
        if (target != nullptr && g_api != nullptr && g_api->hook_remove != nullptr) {
            g_api->hook_remove(target);
        }
        if (original != nullptr) {
            *original = nullptr;
        }
    };
    removeHook(g_staticLoadClassTarget, reinterpret_cast<void**>(&g_originalStaticLoadClass));
    removeHook(g_voiceChatTickTarget, reinterpret_cast<void**>(&g_originalVoiceChatTick));
    removeHook(g_worldTickTarget, reinterpret_cast<void**>(&g_originalWorldTick));
    removeHook(g_listenTarget, reinterpret_cast<void**>(&g_originalListen));
    if (g_apiEos.sendPacket != nullptr) {
        removeHook(reinterpret_cast<void*>(g_apiEos.sendPacket),
                   reinterpret_cast<void**>(&g_originalSendPacket));
    }
    if (g_apiEos.receivePacket != nullptr) {
        removeHook(reinterpret_cast<void*>(g_apiEos.receivePacket),
                   reinterpret_cast<void**>(&g_originalReceivePacket));
    }
    if (g_apiEos.getNextReceivedPacketSize != nullptr) {
        removeHook(reinterpret_cast<void*>(g_apiEos.getNextReceivedPacketSize),
                   reinterpret_cast<void**>(&g_originalGetNextReceivedPacketSize));
    }
    g_staticLoadClassTarget = nullptr;
    g_voiceChatTickTarget = nullptr;
    g_worldTickTarget = nullptr;
    g_listenTarget = nullptr;
    SN2_LOG_INFO("hooks detached");
}

void requestJoin(const std::string& target) {
    if (target.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_joinMutex);
        g_joinTarget = target;
    }
    g_joinRequested.store(true);
    SN2_LOG_INFO("manual join requested: %s", target.c_str());
}

std::string loginOptionsPreview() {
    Tunnel* tunnel = g_tunnel.load(std::memory_order_relaxed);
    if (tunnel != nullptr && !tunnel->loginOptions().empty()) {
        return tunnel->loginOptions();
    }
    const std::wstring wide = gameLoginOptions();
    std::string out;
    out.reserve(wide.size());
    for (wchar_t ch : wide) {
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

bool joinIssued() {
    return g_connectIssued.load(std::memory_order_relaxed);
}

std::string hookStatus() {
    const uint64_t direct = g_directSends.load(std::memory_order_relaxed);
    const uint64_t fallback = g_fallbackSends.load(std::memory_order_relaxed);
    const uint64_t received = g_directReceives.load(std::memory_order_relaxed);
    return "direct_sends=" + std::to_string(direct) + " eos_fallback_sends=" + std::to_string(fallback) +
           " direct_receives=" + std::to_string(received);
}

}  // namespace sn2lan
