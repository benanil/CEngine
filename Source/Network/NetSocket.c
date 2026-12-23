// the UDP transport of Include/Network.h. web has no datagrams: the functions fail there
#include "Include/Network.h"
#include "Include/Platform.h"

#include <SDL3/SDL_stdinc.h>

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
