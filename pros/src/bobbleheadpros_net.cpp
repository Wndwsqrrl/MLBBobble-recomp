// Xbox LIVE / XNet emulation for MLB Bobblehead Pros online play.
//
// Adapted (trimmed) from startupandhold/3on3ArcadeRecomp (MIT),
// src/nhl3on3_net.cpp. NHL uses EA's Blaze backend; Pros does not, so the
// Blaze/LSP/tunnel/lockstep pieces are dropped. Pros talks peer-to-peer over
// raw UDP (NetDll_socket/bind/sendto/recvfrom) on top of the Xbox secure-net
// (XNet) layer, and coordinates through XamSession + friends.
//
// Stage 0 goal: present a signed-in LIVE profile and a working XNet address
// stack so the game clears its network/sign-in checks and reaches its online
// menu. Peer transport stays on the SDK's own sockets using the real IPs we
// resolve here. Everything is gated behind --online and logged with "[bhnet]".
//
// The game's imported surface (from the recompiled code):
//   NetDll_: WSAStartup, WSAGetLastError, socket, bind, closesocket,
//            ioctlsocket, recvfrom, sendto, XNetGetEthernetLinkStatus,
//            XNetGetTitleXnAddr, XNetXnAddrToInAddr, XNetXnAddrToMachineId,
//            XNetQosListen
//   Xam:     XamUserGetSigninState/Info, XamUserGetName, XamUserGetXUID,
//            XamUserCheckPrivilege, XamUserAreUsersFriends, XamSession*

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#include <dlfcn.h>
#endif

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

REXCVAR_DEFINE_BOOL(online, false, "BobbleheadPros/Online",
                    "Emulate a signed-in Xbox LIVE profile and XNet stack for online play");
REXCVAR_DEFINE_STRING(online_ip, "", "BobbleheadPros/Online",
                      "IPv4 advertised to other players (empty = auto-detect the LAN address)");
REXCVAR_DEFINE_STRING(online_gamertag, "", "BobbleheadPros/Online",
                      "Gamertag shown online, up to 15 chars (empty = \"Player\")");

namespace {

using GuestFunc = void (*)(PPCContext&, uint8_t*);

// Finds the SDK runtime's default implementation of an export we override, so
// we can forward to it when --online is off.
GuestFunc ResolveRuntimeExport(const char* name) {
#if defined(_WIN32)
  for (const wchar_t* module : {L"rexruntime.dll", L"rexruntimerd.dll", L"rexruntimed.dll"}) {
    if (HMODULE handle = GetModuleHandleW(module)) {
      if (auto* fn = GetProcAddress(handle, name)) {
        return reinterpret_cast<GuestFunc>(fn);
      }
    }
  }
  return nullptr;
#else
  return reinterpret_cast<GuestFunc>(dlsym(RTLD_NEXT, name));
#endif
}

bool Online() { return REXCVAR_GET(online); }

constexpr uint32_t kSigninStateSignedInToLive = 2;
constexpr uint32_t kEthernetLinkActive100Full = 0x01 | 0x02 | 0x08;
// XNET_GET_XNADDR_DHCP | _GATEWAY | _DNS | _ONLINE
constexpr uint32_t kXnAddrStatusOnline = 0x08 | 0x20 | 0x40 | 0x80;
constexpr uint16_t kVdpPort = 1000;

uint32_t LoadBE32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
void StoreBE16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v);
}
void StoreBE32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}
void StoreBE64(uint8_t* p, uint64_t v) {
  StoreBE32(p, uint32_t(v >> 32));
  StoreBE32(p + 4, uint32_t(v));
}

std::string FormatIp(uint32_t ip) {
  return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xFF) + "." +
         std::to_string((ip >> 8) & 0xFF) + "." + std::to_string(ip & 0xFF);
}

// Guest XNADDR (big-endian; IN_ADDRs in network order).
struct XnAddr {
  uint8_t ina[4];
  uint8_t ina_online[4];
  uint8_t port_online[2];
  uint8_t enet[6];
  uint8_t online[20];
};
static_assert(sizeof(XnAddr) == 36);

uint32_t ResolveIpv4(const std::string& host) {
  if (host.empty()) return 0;
  addrinfo hints{};
  hints.ai_family = AF_INET;
  addrinfo* result = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || !result) {
    return 0;
  }
  uint32_t ip = ntohl(reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr.s_addr);
  freeaddrinfo(result);
  return ip;
}

// The source address the OS would use to reach the internet; sends no packet.
uint32_t DetectLocalIp() {
  auto sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  sockaddr_in remote{};
  remote.sin_family = AF_INET;
  remote.sin_port = htons(53);
  inet_pton(AF_INET, "8.8.8.8", &remote.sin_addr);
  uint32_t ip = 0;
  if (connect(sock, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == 0) {
    sockaddr_in local{};
    socklen_t len = sizeof(local);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
      ip = ntohl(local.sin_addr.s_addr);
    }
  }
#if defined(_WIN32)
  closesocket(sock);
#else
  close(sock);
#endif
  return ip;
}

struct NetState {
  uint32_t local_ip = 0x7F000001;
  uint64_t xuid = 0;
};

const NetState& State() {
  static const NetState state = [] {
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    NetState s;
    const std::string ip_setting = REXCVAR_GET(online_ip);
    uint32_t ip = ip_setting.empty() ? DetectLocalIp() : ResolveIpv4(ip_setting);
    if (ip) {
      s.local_ip = ip;
    }
    // Deterministic online XUID derived from the advertised address.
    s.xuid = 0x0009000000000000ull | (uint64_t(0x4B09) << 32) | s.local_ip;
    REXLOG_INFO("[bhnet] online: local {} xuid {:016X}", FormatIp(s.local_ip), s.xuid);
    return s;
  }();
  return state;
}

// The most recent remote address handed out by XNetXnAddrToInAddr.
std::atomic<uint32_t> g_last_peer_ip{0};

void FillXnAddr(XnAddr& xna, uint32_t ip) {
  std::memset(&xna, 0, sizeof(xna));
  StoreBE32(xna.ina, ip);
  StoreBE32(xna.ina_online, ip);
  StoreBE16(xna.port_online, kVdpPort);
  xna.enet[0] = 0x00;
  xna.enet[1] = 0x22;
  StoreBE32(xna.enet + 2, ip);
  StoreBE32(xna.online, ip);
}

uint32_t XnAddrToIp(const XnAddr& xna) {
  uint32_t online = LoadBE32(xna.ina_online);
  return online ? online : LoadBE32(xna.ina);
}

std::string Gamertag() {
  std::string g = REXCVAR_GET(online_gamertag);
  if (g.empty()) g = "Player";
  return g.substr(0, 15);
}

void StoreGamertag(uint8_t* buffer, uint32_t size) {
  if (!buffer || size == 0) return;
  const std::string g = Gamertag();
  const size_t n = std::min<size_t>(g.size(), size - 1);
  std::memset(buffer, 0, size);
  std::memcpy(buffer, g.data(), n);
}

}  // namespace

// original(ctx, base) forwards to the SDK's default export.
#define BHNET_ORIGINAL(name) static const GuestFunc original = ResolveRuntimeExport(#name)
// One-line call trace (only while online) to map the game's online flow.
#define BHNET_LOG(...)                       \
  do {                                       \
    if (Online()) REXLOG_INFO("[bhnet] " __VA_ARGS__); \
  } while (0)

//----------------------------------------------------------------------------
// Profile: signed in to LIVE with an online XUID.
//----------------------------------------------------------------------------

extern "C" REX_FUNC(__imp__XamUserGetSigninState) {
  BHNET_ORIGINAL(__imp__XamUserGetSigninState);
  if (!Online()) return original(ctx, base);
  const uint32_t user = ctx.r3.u32;
  ctx.r3.u64 = (user == 0) ? kSigninStateSignedInToLive : 0;
  BHNET_LOG("XamUserGetSigninState(user={}) = {}", user, (uint32_t)ctx.r3.u32);
}

extern "C" REX_FUNC(__imp__XamUserGetSigninInfo) {
  BHNET_ORIGINAL(__imp__XamUserGetSigninInfo);
  const uint32_t user = ctx.r3.u32;
  const uint32_t info = ctx.r5.u32;
  original(ctx, base);
  if (Online() && user == 0 && info) {
    StoreBE64(base + info, State().xuid);
    StoreBE32(base + info + 12, kSigninStateSignedInToLive);
    StoreGamertag(base + info + 0x18, 16);  // X_USER_SIGNIN_INFO::szUserName[16]
    ctx.r3.u64 = 0;
    BHNET_LOG("XamUserGetSigninInfo(user=0) -> live");
  }
}

extern "C" REX_FUNC(__imp__XamUserGetName) {
  BHNET_ORIGINAL(__imp__XamUserGetName);
  const uint32_t user = ctx.r3.u32, buffer = ctx.r4.u32, length = ctx.r5.u32;
  original(ctx, base);
  if (Online() && user == 0 && buffer && length) {
    StoreGamertag(base + buffer, std::min<uint32_t>(length, 16));
    ctx.r3.u64 = 0;
  }
}

extern "C" REX_FUNC(__imp__XamUserGetXUID) {
  BHNET_ORIGINAL(__imp__XamUserGetXUID);
  if (!Online() || ctx.r3.u32 != 0 || !ctx.r5.u32) return original(ctx, base);
  StoreBE64(base + ctx.r5.u32, State().xuid);
  ctx.r3.u64 = 0;
}

extern "C" REX_FUNC(__imp__XamUserCheckPrivilege) {
  BHNET_ORIGINAL(__imp__XamUserCheckPrivilege);
  if (!Online()) return original(ctx, base);
  if (ctx.r5.u32) StoreBE32(base + ctx.r5.u32, 1);
  ctx.r3.u64 = 0;
}

//----------------------------------------------------------------------------
// XNet addressing (NetDll_*). r3 is the NetDll caller token; real args from r4.
//----------------------------------------------------------------------------

extern "C" REX_FUNC(__imp__NetDll_XNetGetEthernetLinkStatus) {
  BHNET_ORIGINAL(__imp__NetDll_XNetGetEthernetLinkStatus);
  if (!Online()) return original(ctx, base);
  ctx.r3.u64 = kEthernetLinkActive100Full;
}

extern "C" REX_FUNC(__imp__NetDll_XNetGetTitleXnAddr) {
  BHNET_ORIGINAL(__imp__NetDll_XNetGetTitleXnAddr);
  if (!Online()) return original(ctx, base);
  if (ctx.r4.u32) {
    FillXnAddr(*reinterpret_cast<XnAddr*>(base + ctx.r4.u32), State().local_ip);
  }
  ctx.r3.u64 = kXnAddrStatusOnline;
  BHNET_LOG("XNetGetTitleXnAddr -> {}", FormatIp(State().local_ip));
}

// (caller, const XNADDR* r4, const XNKID* r5, IN_ADDR* out r6)
extern "C" REX_FUNC(__imp__NetDll_XNetXnAddrToInAddr) {
  BHNET_ORIGINAL(__imp__NetDll_XNetXnAddrToInAddr);
  if (!Online()) return original(ctx, base);
  if (!ctx.r4.u32 || !ctx.r6.u32) {
    ctx.r3.u64 = 0x2726;  // WSAEINVAL
    return;
  }
  uint32_t ip = XnAddrToIp(*reinterpret_cast<const XnAddr*>(base + ctx.r4.u32));
  StoreBE32(base + ctx.r6.u32, ip);
  if (ip != State().local_ip) g_last_peer_ip.store(ip);
  ctx.r3.u64 = 0;
  BHNET_LOG("XNetXnAddrToInAddr -> {}", FormatIp(ip));
}

// (caller, const XNADDR* r4, ULONGLONG* machine_id out r5)
extern "C" REX_FUNC(__imp__NetDll_XNetXnAddrToMachineId) {
  BHNET_ORIGINAL(__imp__NetDll_XNetXnAddrToMachineId);
  if (!Online()) return original(ctx, base);
  if (!ctx.r4.u32 || !ctx.r5.u32) {
    ctx.r3.u64 = 0x2726;  // WSAEINVAL
    return;
  }
  uint32_t ip = XnAddrToIp(*reinterpret_cast<const XnAddr*>(base + ctx.r4.u32));
  // Console machine IDs have the top nibble 0xF set.
  StoreBE64(base + ctx.r5.u32, 0xFA00000000000000ull | ip);
  ctx.r3.u64 = 0;
  BHNET_LOG("XNetXnAddrToMachineId -> {}", FormatIp(ip));
}

extern "C" REX_FUNC(__imp__NetDll_XNetQosListen) {
  BHNET_ORIGINAL(__imp__NetDll_XNetQosListen);
  if (!Online()) return original(ctx, base);
  ctx.r3.u64 = 0;  // success
  BHNET_LOG("XNetQosListen");
}
