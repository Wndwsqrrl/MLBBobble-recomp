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
#include <cstdio>
#include <cstring>
#include <filesystem>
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

// Pin the game's UDP socket to this instance's own IP instead of INADDR_ANY.
// On one PC two instances would otherwise collide on the same port; binding to
// the distinct advertised IP (e.g. 127.0.0.1 vs 127.0.0.2) lets loopback
// deliver peer traffic. On real machines this just binds the LAN address.
// NetDll_bind(caller r3, socket r4, sockaddr* r5, namelen r6)
extern "C" REX_FUNC(__imp__NetDll_bind) {
  if (Online() && ctx.r5.u32) {
    uint8_t* sa = base + ctx.r5.u32;
    uint16_t fam = uint16_t((sa[0] << 8) | sa[1]);
    if (fam == 2 /*AF_INET*/) {
      uint16_t port = uint16_t((sa[2] << 8) | sa[3]);
      StoreBE32(sa + 4, State().local_ip);
      BHNET_LOG("NetDll_bind -> {}:{}", FormatIp(State().local_ip), port);
    }
  }
  BHNET_ORIGINAL(__imp__NetDll_bind);
  original(ctx, base);
}

// Trace UDP so we can see the peer handshake. NetDll_sendto(caller r3, socket
// r4, buf r5, len r6, flags r7, to* r8, tolen r9).
extern "C" REX_FUNC(__imp__NetDll_sendto) {
  if (Online() && ctx.r8.u32) {
    static std::atomic<uint32_t> n{0};
    if ((n++ % 60) == 0) {
      uint8_t* sa = base + ctx.r8.u32;
      uint16_t port = uint16_t((sa[2] << 8) | sa[3]);
      BHNET_LOG("sendto {}:{} ({} bytes) #{}", FormatIp(LoadBE32(sa + 4)), port,
                (uint32_t)ctx.r6.u32, (uint32_t)n);
    }
  }
  BHNET_ORIGINAL(__imp__NetDll_sendto);
  original(ctx, base);
}

// NetDll_recvfrom(caller r3, socket r4, buf r5, len r6, flags r7, from* r8, fromlen* r9).
extern "C" REX_FUNC(__imp__NetDll_recvfrom) {
  BHNET_ORIGINAL(__imp__NetDll_recvfrom);
  original(ctx, base);
  if (Online() && (int32_t)ctx.r3.u32 > 0 && ctx.r8.u32) {
    static std::atomic<uint32_t> n{0};
    if ((n++ % 60) == 0) {
      uint8_t* sa = base + ctx.r8.u32;
      uint16_t port = uint16_t((sa[2] << 8) | sa[3]);
      BHNET_LOG("recvfrom {}:{} ({} bytes) #{}", FormatIp(LoadBE32(sa + 4)), port,
                (uint32_t)ctx.r3.u32, (uint32_t)n);
    }
  }
}

//----------------------------------------------------------------------------
// Local matchmaking (Stage 1).
//
// Pros matchmakes through the XGI app's XSessionCreate/XSessionSearch messages
// (XMsgStartIORequest, app 0xFB). On Xbox LIVE a host advertised a session and
// the searcher got back its XSESSION_INFO; here two instances rendezvous
// through a shared registry file. The host writes its XSESSION_INFO (which
// carries its XNADDR -> IP); the searcher returns it as one search result, and
// the game then resolves the host via XNetXnAddrToInAddr and connects over UDP.
// Pros imports no XNetRegisterKey, so no secure-key association is needed.
//----------------------------------------------------------------------------

namespace {

// XGI session messages (XMsgStartIORequest message ids).
constexpr uint32_t kXgiSessionCreate = 0x000B0010;
constexpr uint32_t kXgiSessionSearch = 0x000B0016;
constexpr uint32_t kXsessionCreateHost = 0x00000001;  // XSESSION_CREATE_HOST

// XSESSION_INFO = XNKID[8] + XNADDR[36] + XNKEY[16] = 60 bytes.
constexpr uint32_t kSessionInfoSize = 60;
// XSESSION_SEARCHRESULT = XSESSION_INFO[60] + 6 x u32 (slot counts, props) = 84.
constexpr uint32_t kSearchResultSize = 84;

struct HostRecord {
  uint32_t magic;       // 'BHm1'
  uint32_t pid;         // advertising process
  uint64_t stamp;       // GetTickCount64 at write (process-shared freshness)
  uint8_t info[kSessionInfoSize];  // XSESSION_INFO, guest bytes as advertised
  uint32_t open_public;
  uint32_t open_private;
};
constexpr uint32_t kHostMagic = 0x42486D31;  // 'BHm1'
constexpr uint64_t kHostFreshMs = 120000;    // 2 minutes

// One file per instance (named by pid) in a shared directory, so two processes
// never read-modify-write the same file (that races and clobbers entries).
std::string RegistryDir() {
#if defined(_WIN32)
  char tmp[MAX_PATH];
  DWORD n = GetTempPathA(MAX_PATH, tmp);
  std::string dir = (n > 0 && n < MAX_PATH) ? std::string(tmp, n) : std::string(".\\");
  dir += "bh_online\\";
#else
  std::string dir = "/tmp/bh_online/";
#endif
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

uint32_t SelfPid() {
#if defined(_WIN32)
  return GetCurrentProcessId();
#else
  return (uint32_t)getpid();
#endif
}
uint64_t NowMs() {
#if defined(_WIN32)
  return GetTickCount64();
#else
  return 0;
#endif
}

bool Fresh(const HostRecord& r, uint64_t now) {
  return now >= r.stamp && now - r.stamp <= kHostFreshMs;
}

std::string SelfFile() {
  return RegistryDir() + "bh_online_" + std::to_string(SelfPid()) + ".reg";
}

// Advertise/refresh THIS instance's session in its own file (no cross-process
// write races). Quick Match has both sides advertise and both search.
void WriteHostRecord(const uint8_t* info, uint32_t open_pub, uint32_t open_priv) {
  HostRecord rec{};
  rec.magic = kHostMagic;
  rec.pid = SelfPid();
  rec.stamp = NowMs();
  std::memcpy(rec.info, info, kSessionInfoSize);
  rec.open_public = open_pub;
  rec.open_private = open_priv;
  if (FILE* f = std::fopen(SelfFile().c_str(), "wb")) {
    std::fwrite(&rec, sizeof(rec), 1, f);
    std::fclose(f);
    REXLOG_INFO("[bhnet] advertised host session (pid {})", rec.pid);
  }
}

// Returns true and fills `rec` with a fresh session from ANOTHER instance,
// scanning every per-instance file in the registry directory.
bool ReadHostRecord(HostRecord& rec) {
  const uint32_t self = SelfPid();
  const uint64_t now = NowMs();
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(RegistryDir(), ec)) {
    if (ec) break;
    if (!entry.is_regular_file() || entry.path().extension() != ".reg") continue;
    FILE* f = std::fopen(entry.path().string().c_str(), "rb");
    if (!f) continue;
    HostRecord r;
    size_t got = std::fread(&r, 1, sizeof(r), f);
    std::fclose(f);
    if (got != sizeof(r) || r.magic != kHostMagic || r.pid == self) continue;
    if (!Fresh(r, now)) continue;
    rec = r;
    return true;
  }
  return false;
}

// Handle an XGI session message by (host) advertising or (search) returning a
// peer. Returns true if we filled the buffer (the SDK dispatch then just
// completes the overlapped). `buf` points at the guest message buffer.
bool HandleXgiMessage(uint32_t message, uint8_t* base, uint32_t buffer) {
  if (!Online() || !buffer) return false;
  uint8_t* buf = base + buffer;

  if (message == kXgiSessionCreate) {
    uint32_t flags = LoadBE32(buf + 4);
    uint32_t session_info_ptr = LoadBE32(buf + 20);
    if (!(flags & kXsessionCreateHost) || !session_info_ptr) return false;
    // Build/overwrite the host's XSESSION_INFO: a nominal session id/key and
    // our real XNADDR so searchers can resolve us.
    uint8_t* info = base + session_info_ptr;
    std::memset(info, 0, kSessionInfoSize);
    // XNKID (8): mark as a valid online (non-system-link) session id.
    info[0] = 0x01;
    StoreBE32(info + 4, State().local_ip);
    FillXnAddr(*reinterpret_cast<XnAddr*>(info + 8), State().local_ip);  // hostAddress
    // keyExchangeKey (16) left as a fixed pattern; unused without XNetRegisterKey.
    std::memset(info + 44, 0x5A, 16);
    uint32_t open_pub = LoadBE32(buf + 8);   // num_slots_public
    uint32_t open_priv = LoadBE32(buf + 12);  // num_slots_private
    WriteHostRecord(info, open_pub, open_priv);
    return true;
  }

  if (message == kXgiSessionSearch) {
    uint32_t results_buffer_size = LoadBE32(buf + 24);
    uint32_t search_results_ptr = LoadBE32(buf + 28);
    if (!search_results_ptr) return false;
    HostRecord rec;
    if (!ReadHostRecord(rec)) {
      BHNET_LOG("XSessionSearch: no host advertised yet");
      return false;  // nothing to return; let the search come back empty
    }
    // Need room for header (8) + one result (84).
    if (results_buffer_size && results_buffer_size < 8 + kSearchResultSize) return false;
    uint8_t* out = base + search_results_ptr;
    // XSESSION_SEARCHRESULT_HEADER { u32 count; u32 pResults }
    StoreBE32(out + 0, 1);
    StoreBE32(out + 4, search_results_ptr + 8);
    uint8_t* result = out + 8;
    std::memset(result, 0, kSearchResultSize);
    std::memcpy(result + 0, rec.info, kSessionInfoSize);  // XSESSION_INFO
    StoreBE32(result + 60, rec.open_public);              // dwOpenPublicSlots
    StoreBE32(result + 64, rec.open_private);             // dwOpenPrivateSlots
    StoreBE32(result + 68, 0);                            // dwFilledPublicSlots
    StoreBE32(result + 72, 1);                            // dwFilledPrivateSlots (host)
    StoreBE32(result + 76, 0);                            // cProperties
    StoreBE32(result + 80, 0);                            // pProperties
    REXLOG_INFO("[bhnet] XSessionSearch -> returning host session (pid {})", rec.pid);
    return true;
  }
  return false;
}

}  // namespace

// Matchmaking rides on the XGI session messages. We pre-fill the result buffer,
// then forward to the SDK dispatch (which completes the overlapped).
extern "C" REX_FUNC(__imp__XMsgStartIORequest) {
  BHNET_ORIGINAL(__imp__XMsgStartIORequest);
  // r3=app r4=message r5=overlapped r6=buffer r7=length
  HandleXgiMessage(ctx.r4.u32, base, ctx.r6.u32);
  original(ctx, base);
}

extern "C" REX_FUNC(__imp__XMsgInProcessCall) {
  BHNET_ORIGINAL(__imp__XMsgInProcessCall);
  // r3=app r4=message r5=buffer(param1) r6=param2
  HandleXgiMessage(ctx.r4.u32, base, ctx.r5.u32);
  original(ctx, base);
}
