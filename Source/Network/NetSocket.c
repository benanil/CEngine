// the UDP transport of Include/Network.h. web has no datagrams: the functions fail there
#include "Include/Network.h"
#include "Include/Platform.h"

#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#if !defined(__EMSCRIPTEN__)
#if defined(_WIN32)
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #ifndef SIO_UDP_CONNRESET
        #define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
    #endif
    typedef int SockLen;
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <fcntl.h>
    #include <unistd.h>
    typedef socklen_t SockLen;
    typedef int SOCKET;
    #define INVALID_SOCKET (-1)
    #define closesocket close
#endif

static struct sockaddr_in ToSockAddr(NetAddr addr)
{
    struct sockaddr_in out;
    SDL_memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_addr.s_addr = htonl(addr.ip);
    out.sin_port = htons(addr.port);
    return out;
}

static bool SocketSend(u64 handle, NetAddr to, const void* data, u32 size)
{
    struct sockaddr_in addr = ToSockAddr(to);
    return sendto((SOCKET)handle, (const char*)data, (int)size, 0, (const struct sockaddr*)&addr, sizeof(addr)) == (int)size;
}

static s32 SocketRecv(u64 handle, NetAddr* from, void* data, u32 capacity)
{
    struct sockaddr_in addr;
    SockLen length = sizeof(addr);
    s32 size = (s32)recvfrom((SOCKET)handle, (char*)data, (int)capacity, 0, (struct sockaddr*)&addr, &length);
    if (size <= 0) return 0; // nothing waits, or an oversized datagram that was thrown away
    *from = (NetAddr){ ntohl(addr.sin_addr.s_addr), ntohs(addr.sin_port), 0 };
    return size;
}

static void SocketClose(u64 handle)
{
    closesocket((SOCKET)handle);
#if defined(_WIN32)
    WSACleanup();
#endif
}

bool NetSocket_Open(NetTransport* out, u16 port)
{
#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { AX_WARN("winsock did not start"); return false; }
#endif
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET)
    {
        AX_WARN("no udp socket");
#if defined(_WIN32)
        WSACleanup();
#endif
        return false;
    }

    int broadcast = 1; // the search for servers on the local network
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&broadcast, sizeof(broadcast));
    int bytes = 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&bytes, sizeof(bytes));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char*)&bytes, sizeof(bytes));

    struct sockaddr_in addr = ToSockAddr((NetAddr){ 0u, port, 0 });
    bool ok = bind(s, (const struct sockaddr*)&addr, sizeof(addr)) == 0;
#if defined(_WIN32)
    u_long on = 1;
    ok = ok && ioctlsocket(s, FIONBIO, &on) == 0;
    // without this an unreachable peer makes the next receive fail
    BOOL report = FALSE;
    DWORD returned = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &report, sizeof(report), NULL, 0, &returned, NULL, NULL);
#else
    ok = ok && fcntl(s, F_SETFL, O_NONBLOCK) == 0;
#endif
    if (!ok)
    {
        AX_WARN("udp port %u cannot be used", port);
        SocketClose((u64)s);
        return false;
    }
    *out = (NetTransport){ SocketSend, SocketRecv, SocketClose, (u64)s };
    return true;
}

bool NetSocket_LocalAddress(NetAddr target, NetAddr* out)
{
#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { AX_WARN("winsock did not start"); return false; }
#endif
    bool ok = false;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != INVALID_SOCKET)
    {
        // connecting a datagram socket only picks the route
        struct sockaddr_in to = ToSockAddr(target), local;
        SockLen length = sizeof(local);
        if (connect(s, (const struct sockaddr*)&to, sizeof(to)) == 0 && getsockname(s, (struct sockaddr*)&local, &length) == 0)
        {
            *out = (NetAddr){ ntohl(local.sin_addr.s_addr), 0, 0 };
            ok = out->ip != 0u;
        }
        closesocket(s);
    }
#if defined(_WIN32)
    WSACleanup();
#endif
    return ok;
}
#else
bool NetSocket_Open(NetTransport* out, u16 port)
{
    (void)out; (void)port;
    AX_WARN("no udp on the web");
    return false;
}

bool NetSocket_LocalAddress(NetAddr target, NetAddr* out)
{
    (void)target; (void)out;
    return false;
}
#endif

//------------------------------------------------------------------------
// the relay transport. datagrams to and from the relay start with 'CRL1' and a type:
//   HELLO -> COOKIE{8}          proves the address, requests are padded to 32 bytes
//   HOST{cookie, secret 8} -> HOSTED{code 6}
//   JOIN{cookie, code 6}   -> JOINED{id} or ERROR{reason}
//   DATA{payload}          a player to the relay and back, TO{id, payload} and FROM{id, payload} the host's side
// Net sees the players as 0.0.0.id and the host as 0.0.0.255, no real address looks like that

#define RELAY_MAGIC     0x314C5243u // 'CRL1'
#define RELAY_PADDED    32u
#define RELAY_HOST_IP   255u
#define RELAY_RETRY_MS  500u
#define RELAY_KEEP_MS   3000u

enum { Relay_Hello, Relay_Cookie, Relay_Host, Relay_Hosted, Relay_Join, Relay_Joined, Relay_Error, Relay_Data, Relay_To, Relay_From, Relay_Leave };

struct NetRelay_
{
    NetTransport udp;
    NetAddr server;
    u8   cookie[8];
    u8   secret[8];
    u64  lastControl;
    u32  state;
    bool hosting, hasCookie;
    char code[NET_CODE_LENGTH + 1u];
};

u64 NetRelay_MemorySize(void) { return sizeof(NetRelay); }
u32 NetRelay_State(const NetRelay* relay) { return relay->state; }
const char* NetRelay_Code(const NetRelay* relay) { return relay->hosting && relay->state != NetRelay_Ready ? "" : relay->code; }
NetAddr NetRelay_HostAddress(void) { return (NetAddr){ RELAY_HOST_IP, 1u, 0 }; }

bool NetRelay_ParseCode(const char* text, char out[NET_CODE_LENGTH + 1u])
{
    static const char alphabet[] = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
    u32 length = 0u;
    for (; *text && length < NET_CODE_LENGTH; text++)
    {
        char c = (char)SDL_toupper((u8)*text);
        if (c == ' ') continue;
        if (!SDL_strchr(alphabet, c)) return false;
        out[length++] = c;
    }
    out[length] = '\0';
    return length == NET_CODE_LENGTH && !*text;
}

static u32 RelayBegin(u8* packet, u8 type)
{
    u32 magic = RELAY_MAGIC;
    SDL_memcpy(packet, &magic, 4u);
    packet[4] = type;
    return 5u;
}

// hello, host or join, whichever is due. they are sent again as the keepalive
static void RelayControl(NetRelay* r, u8 type)
{
    u8 packet[RELAY_PADDED] = { 0 };
    RelayBegin(packet, type);
    SDL_memcpy(packet + 5, r->cookie, sizeof(r->cookie));
    if (type == Relay_Host) SDL_memcpy(packet + 13, r->secret, sizeof(r->secret));
    if (type == Relay_Join) SDL_memcpy(packet + 13, r->code, NET_CODE_LENGTH);
    r->udp.send(r->udp.handle, r->server, packet, sizeof(packet));
    r->lastControl = SDL_GetTicks();
}

static void RelayPump(NetRelay* r)
{
    if (r->state > NetRelay_Ready) return;
    u64 wait = r->state == NetRelay_Ready ? RELAY_KEEP_MS : RELAY_RETRY_MS;
    if (r->lastControl && SDL_GetTicks() - r->lastControl < wait) return;
    u8 type = r->hosting ? Relay_Host : Relay_Join;
    RelayControl(r, r->hasCookie ? type : (u8)Relay_Hello);
}

static bool RelaySend(u64 handle, NetAddr to, const void* data, u32 size)
{
    NetRelay* r = (NetRelay*)(uintptr_t)handle;
    if (to.ip > RELAY_HOST_IP) return r->udp.send(r->udp.handle, to, data, size); // direct
    u8 packet[NET_MAX_PACKET + 8u];
    if (size > NET_MAX_PACKET) { AX_WARN("relay packet of %u bytes", size); return false; }
    u32 at = RelayBegin(packet, r->hosting ? Relay_To : Relay_Data);
    if (r->hosting) packet[at++] = (u8)to.ip;
    SDL_memcpy(packet + at, data, size);
    return r->udp.send(r->udp.handle, r->server, packet, at + size);
}

static s32 RelayRecv(u64 handle, NetAddr* from, void* data, u32 capacity)
{
    NetRelay* r = (NetRelay*)(uintptr_t)handle;
    RelayPump(r);
    u8 packet[NET_MAX_PACKET + 8u];
    // bounded: control messages are consumed here
    for (u32 i = 0; i < 64u; i++)
    {
        s32 size = r->udp.recv(r->udp.handle, from, packet, sizeof(packet));
        if (size <= 0) return 0;
        u32 magic = 0u;
        if (size >= 4) SDL_memcpy(&magic, packet, 4u);
        if (from->ip != r->server.ip || from->port != r->server.port || magic != RELAY_MAGIC)
        {
            if (from->ip <= RELAY_HOST_IP) continue; // nobody may pose as a relayed player
            u32 copy = Minu32((u32)size, capacity);
            SDL_memcpy(data, packet, copy);
            return (s32)copy;
        }
        u8 type = size >= 5 ? packet[4] : (u8)0xFF;
        u32 skip = 0u;
        if (type == Relay_Cookie && size >= 13)
        {
            SDL_memcpy(r->cookie, packet + 5, sizeof(r->cookie));
            r->hasCookie = true;
            r->lastControl = 0u;
            RelayPump(r);
        }
        else if (type == Relay_Hosted && r->hosting && size >= 5 + (s32)NET_CODE_LENGTH)
        {
            SDL_memcpy(r->code, packet + 5, NET_CODE_LENGTH);
            r->state = NetRelay_Ready;
        }
        else if (type == Relay_Joined && !r->hosting) r->state = NetRelay_Ready;
        else if (type == Relay_Error && size >= 6)
            r->state = packet[5] == 1u ? NetRelay_NoGame : packet[5] == 2u ? NetRelay_Full : NetRelay_Busy;
        else if (type == Relay_Data && !r->hosting && size > 5) { skip = 5u; *from = NetRelay_HostAddress(); }
        else if (type == Relay_From && r->hosting && size > 6 && packet[5] && packet[5] < RELAY_HOST_IP)
        {
            skip = 6u;
            *from = (NetAddr){ packet[5], 1u, 0 };
        }
        if (skip)
        {
            u32 copy = Minu32((u32)size - skip, capacity);
            SDL_memcpy(data, packet + skip, copy);
            return (s32)copy;
        }
    }
    return 0;
}

static void RelayClose(u64 handle)
{
    NetRelay* r = (NetRelay*)(uintptr_t)handle;
    if (r->hasCookie) RelayControl(r, Relay_Leave);
    if (r->udp.close) r->udp.close(r->udp.handle);
}

NetTransport NetRelay_Wrap(void* memory, NetTransport udp, NetAddr relay, const char* code)
{
    NetRelay* r = (NetRelay*)memory;
    SDL_memset(r, 0, sizeof(*r));
    r->udp = udp;
    r->server = relay;
    r->hosting = code == NULL;
    if (code) SDL_strlcpy(r->code, code, sizeof(r->code));
    for (u32 i = 0; i < sizeof(r->secret); i++) r->secret[i] = (u8)SDL_rand_bits();
    return (NetTransport){ RelaySend, RelayRecv, RelayClose, (u64)(uintptr_t)r };
}

bool NetAddr_Parse(const char* text, u16 defaultPort, NetAddr* out)
{
    if (!text) return false;
    u32 ip = 0u, port = defaultPort;
    if (SDL_strncmp(text, "localhost", 9) == 0) { ip = 0x7F000001u; text += 9; }
    else
    {
        for (u32 i = 0; i < 4u; i++)
        {
            u32 value = 0u, digits = 0u;
            for (; *text >= '0' && *text <= '9' && digits < 4u; text++, digits++) value = value * 10u + (u32)(*text - '0');
            if (!digits || value > 255u) return false;
            ip = (ip << 8) | value;
            if (i < 3u && *text++ != '.') return false;
        }
    }
    if (*text == ':')
    {
        u32 digits = 0u;
        port = 0u;
        for (text++; *text >= '0' && *text <= '9' && digits < 6u; text++, digits++) port = port * 10u + (u32)(*text - '0');
        if (!digits || port == 0u || port > 65535u) return false;
    }
    if (*text) return false;
    *out = (NetAddr){ ip, (u16)port, 0 };
    return true;
}
