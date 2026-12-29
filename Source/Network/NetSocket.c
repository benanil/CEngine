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
//   HOST{cookie, secret 8, name 24, verifier 16, version 2} -> HOSTED{name}, HOSTED_LOCKED{name} with a verifier,
//                                   or ERROR{reason}. an empty name: the relay makes a code
//   JOIN{cookie, name 24, proof 16} -> JOINED{id} or ERROR{reason}
//   LIST{cookie}                    -> ROOMS{total 2, count, count * {name 24, players, max, locked, version 2}}
//   verifier: a slow hash of the password. proof: SHA256(verifier, cookie). the password itself is never sent
//   DATA{payload}          a player to the relay and back, TO{id, payload} and FROM{id, payload} the host's side
//   PEER{id, ip 4, port 2, token 8}  to a player (id 0: the host) and to the host, where the other one is
//   PUNCH{token} -> PUNCHED{token}   player and host to each other, past the relay (hole punching)
//   DIRECT{payload}                  DATA once a PUNCHED came back, without the relay
// Net sees the players as 0.0.0.id and the host as 0.0.0.255, no real address looks like that. which way a datagram
// went does not show up there, so a connection moves to the direct path and back without noticing

#define RELAY_MAGIC     0x314C5243u // 'CRL1'
#define RELAY_PADDED    80u
#define RELAY_HASH      16u   // bytes of a verifier and of a proof
#define RELAY_STRETCH   20000u // rounds, makes guessing from a captured packet slow
#define RELAY_ROOM_BYTES 29u
#define RELAY_HOST_IP   255u
#define RELAY_RETRY_MS  500u
#define RELAY_KEEP_MS   3000u
#define PUNCH_FAST_MS   250u   // while the hole may still open
#define PUNCH_FAST_FOR  5000u
#define PUNCH_SLOW_MS   2000u  // later, in case it opens after all
#define PUNCH_KEEP_MS   1000u  // keeps the routers' ports open
#define PUNCH_DEAD_MS   3500u  // no answer for this long: through the relay again. under NET_TIMEOUT_MS
#define PEER_FORGET_MS  10000u

enum { Relay_Hello, Relay_Cookie, Relay_Host, Relay_Hosted, Relay_Join, Relay_Joined, Relay_Error, Relay_Data, Relay_To, Relay_From, Relay_Leave,
       Relay_Peer, Relay_Punch, Relay_Punched, Relay_Direct, Relay_List, Relay_Rooms, Relay_HostedLocked };

// the other end of a relayed connection. slot 0 is the host, the players of a host are 1..
typedef struct RelayPeer_
{
    NetAddr direct;
    u8   token[8];
    u64  since, lastInfo, lastPunch, lastHeard;
    bool known, open; // open: a punch went there and back lately
} RelayPeer;

struct NetRelay_
{
    NetTransport udp;
    NetAddr server;
    u8   cookie[8];
    u8   secret[8];
    u64  lastControl;
    u32  state;
    bool hosting, hasCookie, locked;
    u8   verifier[RELAY_HASH];
    char room[NET_ROOM_LENGTH];
    RelayPeer peers[NET_MAX_PEERS];
};

u64 NetRelay_MemorySize(void) { return sizeof(NetRelay); }
u32 NetRelay_State(const NetRelay* relay) { return relay->state; }
const char* NetRelay_Room(const NetRelay* relay) { return relay->hosting && relay->state != NetRelay_Ready ? "" : relay->room; }
NetAddr NetRelay_HostAddress(void) { return (NetAddr){ RELAY_HOST_IP, 1u, 0 }; }

bool NetRelay_ParseRoom(const char* text, char out[NET_ROOM_LENGTH])
{
    u32 length = 0u;
    bool space = false;
    SDL_memset(out, 0, NET_ROOM_LENGTH);
    for (; *text; text++)
    {
        u8 c = (u8)*text;
        if (c == ' ') { space = length > 0u; continue; }
        if (c < 32u || c == 127u || length + (u32)space + 1u >= NET_ROOM_LENGTH) return false;
        if (space) out[length++] = ' ';
        space = false;
        out[length++] = (char)SDL_toupper(c);
    }
    return length >= 3u;
}

static u32 RelayBegin(u8* packet, u8 type)
{
    u32 magic = RELAY_MAGIC;
    SDL_memcpy(packet, &magic, 4u);
    packet[4] = type;
    return 5u;
}

// SHA-256 of up to 119 bytes: two blocks
static void Sha256(const u8* data, u32 size, u8 out[32])
{
    static const u32 k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
    u32 h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    u8 block[128] = { 0 };
    u32 blocks = size + 9u <= 64u ? 1u : 2u;
    SDL_memcpy(block, data, size);
    block[size] = 0x80u;
    for (u32 i = 0; i < 4u; i++) block[blocks * 64u - 1u - i] = (u8)(((u64)size * 8u) >> (8u * i));
    for (u32 b = 0; b < blocks; b++)
    {
        u32 w[64], v[8];
        for (u32 i = 0; i < 16u; i++)
        {
            const u8* p = block + b * 64u + i * 4u;
            w[i] = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
        }
        #define ROR(x, n) (((x) >> (n)) | ((x) << (32u - (n))))
        for (u32 i = 16u; i < 64u; i++)
            w[i] = w[i - 16u] + (ROR(w[i - 15u], 7u) ^ ROR(w[i - 15u], 18u) ^ (w[i - 15u] >> 3)) + w[i - 7u] + (ROR(w[i - 2u], 17u) ^ ROR(w[i - 2u], 19u) ^ (w[i - 2u] >> 10));
        SDL_memcpy(v, h, sizeof(v));
        for (u32 i = 0; i < 64u; i++)
        {
            u32 t1 = v[7] + (ROR(v[4], 6u) ^ ROR(v[4], 11u) ^ ROR(v[4], 25u)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
            u32 t2 = (ROR(v[0], 2u) ^ ROR(v[0], 13u) ^ ROR(v[0], 22u)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
            for (u32 j = 7u; j > 0u; j--) v[j] = v[j - 1u];
            v[4] += t1;
            v[0] = t1 + t2;
        }
        #undef ROR
        for (u32 i = 0; i < 8u; i++) h[i] += v[i];
    }
    for (u32 i = 0; i < 32u; i++) out[i] = (u8)(h[i / 4u] >> (24u - 8u * (i % 4u)));
}

// what the relay keeps of a password
static void PasswordVerifier(const char* password, u8 out[RELAY_HASH])
{
    u8 in[32u + 64u], hash[32] = { 0 };
    u32 length = Minu32((u32)SDL_strlen(password), 63u);
    SDL_memcpy(in + 32, password, length);
    static const char domain[32] = "CEngine co-op room password";
    SDL_memcpy(hash, domain, sizeof(hash));
    for (u32 i = 0; i < RELAY_STRETCH; i++)
    {
        SDL_memcpy(in, hash, sizeof(hash));
        Sha256(in, 32u + length, hash);
    }
    SDL_memcpy(out, hash, RELAY_HASH);
}

// hello, host or join, whichever is due. they are sent again as the keepalive
static void RelayControl(NetRelay* r, u8 type)
{
    u8 packet[RELAY_PADDED] = { 0 };
    RelayBegin(packet, type);
    SDL_memcpy(packet + 5, r->cookie, sizeof(r->cookie));
    if (type == Relay_Host) SDL_memcpy(packet + 13, r->secret, sizeof(r->secret));
    if (type == Relay_Host) SDL_memcpy(packet + 21, r->room, NET_ROOM_LENGTH);
    if (type == Relay_Host)
    {
        if (r->locked) SDL_memcpy(packet + 45, r->verifier, RELAY_HASH);
        packet[61] = (u8)(NET_PROTOCOL_VERSION >> 8);
        packet[62] = (u8)NET_PROTOCOL_VERSION;
    }
    if (type == Relay_Join) SDL_memcpy(packet + 13, r->room, NET_ROOM_LENGTH);
    if (type == Relay_Join && r->locked)
    {
        u8 in[RELAY_HASH + 8u], hash[32];
        SDL_memcpy(in, r->verifier, RELAY_HASH);
        SDL_memcpy(in + RELAY_HASH, r->cookie, 8u);
        Sha256(in, sizeof(in), hash);
        SDL_memcpy(packet + 37, hash, RELAY_HASH);
    }
    r->udp.send(r->udp.handle, r->server, packet, sizeof(packet));
    r->lastControl = SDL_GetTicks();
}

u32 NetRelay_DirectPeers(const NetRelay* relay)
{
    u32 count = 0u;
    for (u32 i = 0; i < NET_MAX_PEERS; i++) count += relay->peers[i].open;
    return count;
}

static void SendPunch(NetRelay* r, u8 type, NetAddr to, const u8* token)
{
    u8 packet[13];
    u32 at = RelayBegin(packet, type);
    SDL_memcpy(packet + at, token, 8u);
    r->udp.send(r->udp.handle, to, packet, sizeof(packet));
}

// runs without the relay too: a direct connection outlives it
static void PunchPump(NetRelay* r)
{
    u64 now = SDL_GetTicks();
    for (u32 i = 0; i < NET_MAX_PEERS; i++)
    {
        RelayPeer* p = &r->peers[i];
        if (!p->known) continue;
        if (p->open && now - p->lastHeard > PUNCH_DEAD_MS)
        {
            p->open = false;
            p->since = now;
            AX_LOG("peer %u: direct path lost, back through the relay", i);
        }
        if (!p->open && now - p->lastInfo > PEER_FORGET_MS) { p->known = false; continue; }
        u64 wait = now - p->since < PUNCH_FAST_FOR ? PUNCH_FAST_MS : PUNCH_SLOW_MS;
        if (p->open) wait = PUNCH_KEEP_MS;
        if (p->lastPunch && now - p->lastPunch < wait) continue;
        p->lastPunch = now;
        SendPunch(r, Relay_Punch, p->direct, p->token);
    }
}

// the relay says where the other end is
static void PeerInfo(NetRelay* r, const u8* info)
{
    u32 id = info[0];
    if (r->hosting ? (id == 0u || id >= NET_MAX_PEERS) : id != 0u) { AX_WARN("relay named peer %u", id); return; }
    RelayPeer* p = &r->peers[id];
    NetAddr addr = { (u32)info[1] << 24 | (u32)info[2] << 16 | (u32)info[3] << 8 | info[4], (u16)(info[5] << 8 | info[6]), 0 };
    if (addr.ip <= RELAY_HOST_IP || addr.port == 0u) { AX_WARN("relay named no address for peer %u", id); return; }
    if (!p->known || SDL_memcmp(p->token, info + 7, sizeof(p->token)) != 0)
    {
        SDL_memset(p, 0, sizeof(*p));
        SDL_memcpy(p->token, info + 7, sizeof(p->token));
        p->direct = addr;
        p->since = SDL_GetTicks();
        p->known = true;
    }
    p->lastInfo = SDL_GetTicks();
}

// a datagram straight from another player. returns the payload's offset, 0 when there is nothing for Net
static u32 DirectPacket(NetRelay* r, NetAddr* from, const u8* packet, s32 size)
{
    u8 type = packet[4];
    for (u32 i = 0; i < NET_MAX_PEERS; i++)
    {
        RelayPeer* p = &r->peers[i];
        if (!p->known) continue;
        bool sameAddr = p->direct.ip == from->ip && p->direct.port == from->port;
        if (type == Relay_Direct)
        {
            if (!sameAddr || size <= 5) continue;
            *from = r->hosting ? (NetAddr){ i, 1u, 0 } : NetRelay_HostAddress();
            return 5u;
        }
        if (size != 13 || SDL_memcmp(p->token, packet + 5, sizeof(p->token)) != 0) continue;
        // the port the other router really uses can differ from the one the relay saw
        if (!p->open) p->direct = *from;
        if (type == Relay_Punch) SendPunch(r, Relay_Punched, *from, p->token);
        else
        {
            if (!p->open) AX_LOG("peer %u: direct path open", i);
            p->direct = *from;
            p->lastHeard = SDL_GetTicks();
            p->open = true;
        }
        return 0u;
    }
    return 0u;
}

static void RelayPump(NetRelay* r)
{
    PunchPump(r);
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
    u32 slot = r->hosting ? to.ip : 0u;
    bool direct = slot < NET_MAX_PEERS && r->peers[slot].open;
    u8 type = r->hosting ? Relay_To : Relay_Data;
    if (direct) type = Relay_Direct;
    u32 at = RelayBegin(packet, type);
    if (type == Relay_To) packet[at++] = (u8)to.ip;
    SDL_memcpy(packet + at, data, size);
    return r->udp.send(r->udp.handle, direct ? r->peers[slot].direct : r->server, packet, at + size);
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
            if (magic == RELAY_MAGIC && size >= 5 && packet[4] >= Relay_Punch)
            {
                u32 at = DirectPacket(r, from, packet, size);
                if (!at) continue;
                u32 length = Minu32((u32)size - at, capacity);
                SDL_memcpy(data, packet + at, length);
                return (s32)length;
            }
            if (r->hosting && r->locked) continue; // the password is asked by the relay, nobody gets around it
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
        else if (type == Relay_Hosted && r->hosting && r->locked)
        {
            if (r->state <= NetRelay_Ready) RelayControl(r, Relay_Leave); // it would let anybody in
            r->state = NetRelay_OldServer;
        }
        else if ((type == Relay_Hosted || type == Relay_HostedLocked) && r->hosting && size >= 5 + 3 && size < 5 + (s32)NET_ROOM_LENGTH)
        {
            SDL_memset(r->room, 0, sizeof(r->room));
            SDL_memcpy(r->room, packet + 5, (u32)size - 5u);
            r->state = NetRelay_Ready;
        }
        else if (type == Relay_Joined && !r->hosting) r->state = NetRelay_Ready;
        else if (type == Relay_Peer && size == 5 + 15) PeerInfo(r, packet + 5);
        else if (type == Relay_Error && size >= 6)
        {
            static const u32 states[6] = { NetRelay_Busy, NetRelay_NoGame, NetRelay_Full, NetRelay_Busy, NetRelay_Taken, NetRelay_Password };
            r->state = states[packet[5] < 6u ? packet[5] : 0u];
        }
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

NetTransport NetRelay_Wrap(void* memory, NetTransport udp, NetAddr relay, bool host, const char* room, const char* password)
{
    NetRelay* r = (NetRelay*)memory;
    SDL_memset(r, 0, sizeof(*r));
    r->udp = udp;
    r->server = relay;
    r->hosting = host;
    if (room) SDL_strlcpy(r->room, room, sizeof(r->room));
    r->locked = password && password[0];
    if (r->locked) PasswordVerifier(password, r->verifier);
    for (u32 i = 0; i < sizeof(r->secret); i++) r->secret[i] = (u8)SDL_rand_bits();
    return (NetTransport){ RelaySend, RelayRecv, RelayClose, (u64)(uintptr_t)r };
}

void NetRelay_AskRooms(const NetTransport* transport, NetAddr relay, NetRoomQuery* query)
{
    u8 packet[RELAY_PADDED] = { 0 };
    RelayBegin(packet, query->hasCookie ? (u8)Relay_List : (u8)Relay_Hello);
    SDL_memcpy(packet + 5, query->cookie, sizeof(query->cookie));
    transport->send(transport->handle, relay, packet, sizeof(packet));
}

bool NetRelay_PollRooms(const NetTransport* transport, NetAddr relay, NetRoomQuery* query, NetRoom* rooms, u32* count, u32* total)
{
    u8 packet[NET_MAX_PACKET];
    NetAddr from;
    for (u32 n = 0; n < 16u; n++)
    {
        s32 size = transport->recv(transport->handle, &from, packet, sizeof(packet));
        if (size <= 0) return false;
        u32 magic = 0u;
        if (size >= 5) SDL_memcpy(&magic, packet, 4u);
        if (from.ip != relay.ip || from.port != relay.port || magic != RELAY_MAGIC) continue;
        if (packet[4] == Relay_Cookie && size >= 13)
        {
            SDL_memcpy(query->cookie, packet + 5, sizeof(query->cookie));
            query->hasCookie = true;
            NetRelay_AskRooms(transport, relay, query);
        }
        else if (packet[4] == Relay_Rooms && size >= 8)
        {
            u32 num = packet[7];
            if (num > NET_ROOMS_MAX || (u32)size != 8u + num * RELAY_ROOM_BYTES) { AX_WARN("broken room list"); continue; }
            u32 kept = 0u;
            for (u32 i = 0; i < num; i++)
            {
                const u8* e = packet + 8u + i * RELAY_ROOM_BYTES;
                char name[NET_ROOM_LENGTH + 1u] = { 0 };
                SDL_memcpy(name, e, NET_ROOM_LENGTH);
                NetRoom* room = &rooms[kept];
                SDL_memset(room, 0, sizeof(*room));
                if (!NetRelay_ParseRoom(name, room->name)) continue;
                room->players = e[24];
                room->maxPlayers = e[25];
                room->locked = e[26] != 0u;
                room->version = (u16)(e[27] << 8 | e[28]);
                kept++;
            }
            *count = kept;
            *total = (u32)(packet[5] << 8 | packet[6]);
            return true;
        }
    }
    return false;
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
