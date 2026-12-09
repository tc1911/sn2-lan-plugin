#include <windows.h>

#include <sn2/sn2.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

#include "config.h"
#include "control.h"
#include "hooks.h"
#include "log.h"
#include "tunnel.h"

namespace {

const Sn2Api* g_api = nullptr;
Sn2Api g_apiCopy{};

sn2lan::Tunnel g_tunnel;
sn2lan::Config g_config;
sn2lan::control::Server g_control;
std::wstring g_pluginDir;
std::wstring g_configPath;

std::string trim(const std::string& text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return std::string();
    }
    const size_t last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}

bool parseHostPort(const std::string& target, std::string* host, uint16_t* port) {
    const size_t colon = target.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= target.size()) {
        if (target.empty()) {
            return false;
        }
        *host = target;
    } else {
        *host = target.substr(0, colon);
        const long value = std::strtol(target.c_str() + colon + 1, nullptr, 10);
        if (value <= 0 || value > 65535) {
            return false;
        }
        *port = static_cast<uint16_t>(value);
    }
    return !host->empty();
}

std::wstring moduleDirectory() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&moduleDirectory), &self)) {
        return L".";
    }
    wchar_t path[MAX_PATH] = {0};
    if (GetModuleFileNameW(self, path, MAX_PATH) == 0) {
        return L".";
    }
    std::wstring dir(path);
    const size_t slash = dir.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : dir.substr(0, slash);
}

std::wstring envPath(const wchar_t* name) {
    wchar_t buffer[32768] = {0};
    const DWORD len = GetEnvironmentVariableW(name, buffer, 32768);
    if (len == 0 || len >= 32768) {
        return std::wstring();
    }
    return std::wstring(buffer, len);
}

std::wstring joinPath(const std::wstring& dir, const wchar_t* name) {
    std::wstring out = dir;
    if (!out.empty() && out.back() != L'\\' && out.back() != L'/') {
        out += L'\\';
    }
    out += name;
    return out;
}

void print(const std::string& text) {
    if (g_api != nullptr && g_api->print != nullptr) {
        g_api->print(text.c_str());
    }
}

std::string format(const char* fmt, ...) {
    char buffer[2048];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    return std::string(buffer);
}

void printStatus() {
    const bool ready = g_tunnel.hostReady();
    print(format("mode      : %s", g_config.forceIpDriver ? "ip (plain UDP)" : "eos tunnel"));
    print(format("handshake : tcp %u %s", g_config.controlPort,
                 g_control.running() ? "(listening)" : "(not listening)"));
    print(format("host room : %s", ready ? "open (this machine hosts)"
                                         : "closed - click Create multiplayer in game"));
    print(format("peers     : %zu", g_tunnel.peerCount()));
    print(format("identity  : %s", sn2lan::loginOptionsPreview().empty()
                                       ? "waiting for account login (SteamID only)"
                                       : "ready (SonarPlayerId + SteamID)"));
    print(format("hooks     : %s", sn2lan::hooksInstalled() ? "installed" : "not installed"));
    print(format("traffic   : %s", sn2lan::hookStatus().c_str()));
}

bool startControlServer(uint16_t port) {
    g_control.stop();
    const bool ok = g_control.start(port, [] { return g_tunnel.hostReady(); });
    if (ok) {
        SN2_LOG_INFO("handshake port %u (tcp) is listening", port);
    } else {
        SN2_LOG_WARN("control server failed to bind TCP %u (in use? firewall?)", port);
    }
    return ok;
}

void handleJoin(const std::string& target) {
    if (!g_config.forceIpDriver) {
        sn2lan::requestJoin(target);
        return;
    }
    std::thread([target]() {
        std::string host;
        uint16_t port = g_config.controlPort;
        if (!parseHostPort(target, &host, &port)) {
            print("usage: join <ip[:port]>   e.g. join 118.190.134.70:7777");
            return;
        }
        print(format("connecting to %s:%u ...", host.c_str(), port));
        SN2_LOG_INFO("probe %s:%u (tcp handshake)", host.c_str(), port);
        sn2lan::control::Status status = sn2lan::control::Status::NotReady;
        std::string error;
        if (!sn2lan::control::probe(host, port, &status, &error)) {
            SN2_LOG_WARN("handshake with %s:%u failed: %s", host.c_str(), port, error.c_str());
            print(format("handshake failed: %s (check the address, frp mapping and firewall)",
                         error.c_str()));
            return;
        }
        if (status == sn2lan::control::Status::NotReady) {
            SN2_LOG_INFO("host %s:%u is online but has not created a multiplayer session yet",
                         host.c_str(), port);
            print("host is online, but it has not clicked Create multiplayer yet");
            return;
        }
        if (status == sn2lan::control::Status::VersionMismatch) {
            print("host runs a different mod version - update both sides");
            return;
        }
        SN2_LOG_INFO("handshake ok, joining %s:%u", host.c_str(), port);
        print(format("handshake ok, joining %s:%u ...", host.c_str(), port));
        sn2lan::requestJoin(host + ":" + std::to_string(port));
    }).detach();
}

void commandJoin(int argc, const char* const* argv, void*) {
    if (argc < 2 || argv[1] == nullptr || argv[1][0] == '\0') {
        print("usage: join <ip[:port]>   e.g. join 118.190.134.70:7777");
        return;
    }
    handleJoin(argv[1]);
}

void commandStatus(int, const char* const*, void*) {
    printStatus();
}

void commandPort(int argc, const char* const* argv, void*) {
    if (argc < 2 || argv[1] == nullptr) {
        print("usage: port <1-65535>");
        return;
    }
    const long value = std::strtol(argv[1], nullptr, 10);
    if (value <= 0 || value > 65535) {
        print("usage: port <1-65535>");
        return;
    }
    g_config.controlPort = static_cast<uint16_t>(value);
    startControlServer(g_config.controlPort);
    print(format("handshake port set to %u", g_config.controlPort));
}

void commandVersion(int, const char* const*, void*) {
    print(format("SN2LAN 0.2.2 (%s mode, plugin)", g_config.forceIpDriver ? "ip" : "eos"));
}

int registerCommand(const char* name, const char* help, Sn2CommandFn fn) {
    const int result = g_api->register_command(name, help, fn, nullptr);
    if (result != 0) {
        SN2_LOG_ERROR("register_command(%s) failed: %d", name, result);
    }
    return result;
}

bool startPlugin() {
    if (g_api == nullptr || g_api->register_command == nullptr ||
        g_api->hook_install == nullptr || g_api->print == nullptr) {
        return false;
    }

    g_pluginDir = moduleDirectory();
    g_configPath = envPath(L"SN2LAN_CONFIG");
    if (g_configPath.empty()) {
        g_configPath = joinPath(g_pluginDir, L"sn2lan.ini");
    }

    std::string error;
    const bool configOk = sn2lan::loadConfig(g_configPath, &g_config, &error);
    if (!configOk) {
        if (error == "config file not found") {
            SN2_LOG_INFO("no sn2lan.ini; using built-in defaults (ip mode, handshake tcp %u)",
                         g_config.controlPort);
        } else {
            SN2_LOG_WARN("no usable sn2lan.ini (%s); using defaults", error.c_str());
        }
    }

    if (!g_config.enabled) {
        SN2_LOG_INFO("disabled in sn2lan.ini, staying idle");
        return true;
    }

    sn2lan::Tunnel::Options options;
    options.isHost = g_config.isHost;
    options.socketName = g_config.socketName;
    options.bindAddress = g_config.bindAddress;
    options.bindPort = g_config.bindPort;
    options.hostAddress = g_config.hostAddress;
    options.hostPort = g_config.hostPort;
    options.mtu = g_config.mtu;
    options.debug = g_config.debug;
    options.passthroughUntilSeen = g_config.passthroughUntilSeen;
    options.peerTimeoutMs = g_config.peerTimeoutMs;
    options.forceIpDriver = g_config.forceIpDriver;
    options.autoConnect = g_config.autoConnect;
    options.loginOptions = g_config.loginOptions;
    options.autoConnectDelaySec = g_config.autoConnectDelaySec;
    options.skipEosHooks = g_config.skipEosHooks;

    if (g_config.forceIpDriver) {
        g_tunnel.configure(options);
    } else if (!g_tunnel.start(options)) {
        SN2_LOG_ERROR("tunnel failed to start");
        return false;
    }

    if (!sn2lan::hooksInstall(g_api, &g_tunnel)) {
        SN2_LOG_ERROR("hook installation failed");
        g_tunnel.stop();
        return false;
    }

    startControlServer(g_config.controlPort);
    registerCommand("join", "connect to a host: join <ip[:port]>", &commandJoin);
    registerCommand("status", "show mode, listen state, peers, identity", &commandStatus);
    registerCommand("port", "change the handshake port (default 7777)", &commandPort);
    registerCommand("sn2lan", "show the SN2LAN plugin version", &commandVersion);

    print(format("SN2LAN 0.2.2 (%s mode) ready: type join <ip[:port]>",
                 g_config.forceIpDriver ? "ip" : "eos"));
    print("host: click Create multiplayer in the game.");
    SN2_LOG_INFO("SN2LAN started (mode=%s, handshake tcp %u)",
                 g_config.forceIpDriver ? "ip" : "eos", g_config.controlPort);
    return true;
}

}  // namespace

SN2_PLUGIN_ENTRY(api) {
    if (api == nullptr || api->struct_size < sizeof(Sn2Api) ||
        api->abi_version != SN2_ABI_VERSION) {
        return 1;
    }
    g_api = api;
    g_apiCopy = *api;
    sn2lan::logSetApi(&g_apiCopy);
    SN2_LOG_INFO("SN2LAN plugin starting (loader %s)",
                 api->loader_version != nullptr ? api->loader_version() : "unknown");
    if (!startPlugin()) {
        return 2;
    }
    return 0;
}
