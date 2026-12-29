// headless tests of Source/Network: a virtual network with loss, reordering and duplicates on a virtual clock, then
// the real sockets on localhost. no window, no engine. Tests/RunNetTest.bat builds and runs it
#include "Include/Network.h"
#include "Include/Sha256.h"

#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_process.h>

static int gChecks, gFailures;
#define CHECK(cond) do { gChecks++; if (!(cond)) { gFailures++; SDL_Log("FAIL %s:%d  %s", __FILE__, __LINE__, #cond); } } while (0)

//------------------------------------------------------------------------
// the virtual network: an endpoint is its index, its address is 10.0.0.index

#define NODES       8u
#define FLIGHT      8192u

typedef struct Flight_ { u64 at; u32 from, to, size; bool used; u8 data[NET_MAX_PACKET]; } Flight;

static Flight gFlight[FLIGHT];
static u64    gNow, gRandom = 12345u;
static f32    gLoss, gDuplicate;
static u32    gDelay, gJitter, gNumSent, gNumLost;
static bool   gCut[NODES]; // nothing from or to it arrives

static f32 Random01(void) { return SDL_randf_r(&gRandom); }

static void Enqueue(u32 from, u32 to, const void* data, u32 size)
{
    for (u32 i = 0; i < FLIGHT; i++)
    {
        Flight* f = &gFlight[i];
        if (f->used) continue;
        f->used = true;
        f->from = from;
        f->to = to;
        f->size = size;
        f->at = gNow + gDelay + (u64)(Random01() * (f32)gJitter); // the jitter reorders
        SDL_memcpy(f->data, data, size);
        return;
    }
    gNumLost++;
}

static bool VirtualSend(u64 handle, NetAddr to, const void* data, u32 size)
{
    u32 from = (u32)handle, node = to.ip & 0xFFu;
    gNumSent++;
    CHECK(size <= NET_MAX_PACKET);
    if (node >= NODES || gCut[from] || gCut[node] || Random01() < gLoss) { gNumLost++; return true; }
    Enqueue(from, node, data, size);
    if (Random01() < gDuplicate) Enqueue(from, node, data, size);
    return true;
}

static s32 VirtualRecv(u64 handle, NetAddr* from, void* data, u32 capacity)
{
    Flight* best = NULL;
    for (u32 i = 0; i < FLIGHT; i++)
    {
        Flight* f = &gFlight[i];
        if (f->used && f->to == (u32)handle && f->at <= gNow && (!best || f->at < best->at)) best = f;
    }
    if (!best) return 0;
    best->used = false;
    *from = (NetAddr){ 0x0A000000u | best->from, (u16)(1000u + best->from), 0 };
    SDL_memcpy(data, best->data, Minu32(best->size, capacity));
    return (s32)best->size;
}

static NetTransport Virtual(u32 node) { return (NetTransport){ VirtualSend, VirtualRecv, NULL, node }; }
static NetAddr NodeAddr(u32 node) { return (NetAddr){ 0x0A000000u | node, (u16)(1000u + node), 0 }; }

//------------------------------------------------------------------------
// what arrived

#define BLOB_BYTES (1536u * 1024u)

typedef struct Side_
{
    Net* net;
    u32  connects, disconnects, lastReason;
    u32  nextReliable[NET_MAX_PEERS]; // the number the next reliable message has to carry
    u32  lastUnreliable[NET_MAX_PEERS];
    u32  unreliable, blobs, blobAt;
    bool broken;
} Side;

static u8 gBlobSource[BLOB_BYTES], gBlobTarget[BLOB_BYTES];

// kind, number, then bytes that follow from the number
static u32 MakeMessage(u8* out, u8 kind, u32 number)
{
    u32 size = 5u + (number * 37u) % (NET_MAX_MESSAGE - 5u);
    out[0] = kind;
    SDL_memcpy(out + 1, &number, 4u);
    for (u32 i = 5; i < size; i++) out[i] = (u8)(number + i);
    return size;
}

static void OnEvent(void* user, const NetEvent* e)
{
    Side* side = (Side*)user;
    if (e->type == NetEvent_Connected) side->connects++;
    else if (e->type == NetEvent_Disconnected) { side->disconnects++; side->lastReason = e->reason; }
    else if (e->type == NetEvent_Blob)
    {
        side->blobs++;
        side->blobAt = side->nextReliable[e->peer];
        if (e->size != BLOB_BYTES || SDL_memcmp(e->data, gBlobSource, BLOB_BYTES) != 0) side->broken = true;
    }
    else
    {
        u8 expected[NET_MAX_MESSAGE];
        u32 number = 0u;
        if (e->size < 5u) { side->broken = true; return; }
        SDL_memcpy(&number, e->data + 1, 4u);
        u32 size = MakeMessage(expected, e->data[0], number);
        if (size != e->size || SDL_memcmp(expected, e->data, size) != 0) side->broken = true;
        if (e->data[0] == 1u)
        {
            if (number != side->nextReliable[e->peer]) side->broken = true;
            side->nextReliable[e->peer] = number + 1u;
        }
        else
        {
            if (number <= side->lastUnreliable[e->peer]) side->broken = true; // never older than one before
            side->lastUnreliable[e->peer] = number;
            side->unreliable++;
        }
    }
}

static void Step(Side* sides, u32 count, u32 ms)
{
    gNow += ms;
    for (u32 i = 0; i < count; i++) if (sides[i].net) Net_Update(sides[i].net, gNow, OnEvent, &sides[i]);
    for (u32 i = 0; i < count; i++) if (sides[i].net) Net_Flush(sides[i].net, gNow);
}

static void Run(Side* sides, u32 count, u32 ms)
{
    for (u32 t = 0; t < ms; t += 16u) Step(sides, count, 16u);
}

static void ResetNetwork(f32 loss, f32 duplicate, u32 delay, u32 jitter)
{
    SDL_memset(gFlight, 0, sizeof(gFlight));
    SDL_memset(gCut, 0, sizeof(gCut));
    gLoss = loss; gDuplicate = duplicate; gDelay = delay; gJitter = jitter;
    gNumSent = gNumLost = 0u;
}

static Net* MakeNet(u32 node, bool server, u32 maxPeers)
{
    return Net_Create(SDL_aligned_alloc(16, Net_MemorySize()), Virtual(node), server, maxPeers);
}

static void FreeSides(Side* sides, u32 count)
{
    for (u32 i = 0; i < count; i++)
    {
        if (!sides[i].net) continue;
        Net_Destroy(sides[i].net, gNow);
        SDL_aligned_free(sides[i].net);
    }
}

//------------------------------------------------------------------------

static void TestTraffic(f32 loss, u32 jitter)
{
    ResetNetwork(loss, 0.05f, 20u, jitter);
    Side sides[4] = { 0 }; // the server and three players
    sides[0].net = MakeNet(0, true, 3);
    for (u32 i = 1; i < 4; i++)
    {
        char name[8] = { 'p', (char)('0' + i), 0 };
        sides[i].net = MakeNet(i, false, 1);
        CHECK(Net_Connect(sides[i].net, NodeAddr(0), name, gNow));
    }
    Run(sides, 4, 3000u);
    CHECK(sides[0].connects == 3u);
    for (u32 i = 1; i < 4; i++) CHECK(sides[i].connects == 1u && Net_Connected(sides[i].net, 0));

    const u32 total = 600u;
    u32 sentUp = 0u, sentDown = 0u, unreliable = 1u;
    Net_SetBlobBuffer(sides[1].net, gBlobTarget, BLOB_BYTES);
    u32 blobPeer = NET_MAX_PEERS;
    for (u32 p = 0; p < 3; p++) if (SDL_strcmp(Net_PeerName(sides[0].net, p), "p1") == 0) blobPeer = p;
    CHECK(blobPeer < 3u);
    u32 blobAfter = 0u;
    bool blobSent = false;
    for (u32 step = 0; step < 4000u; step++)
    {
        u8 message[NET_MAX_MESSAGE];
        for (u32 n = 0; n < 4u && sentDown < total; n++, sentDown++)
        {
            u32 size = MakeMessage(message, 1u, sentDown);
            for (u32 p = 0; p < 3; p++) CHECK(Net_Send(sides[0].net, p, NetChannel_Reliable, message, size));
            if (!blobSent && sentDown == total / 2u)
            {
                CHECK(Net_SendBlob(sides[0].net, blobPeer, gBlobSource, BLOB_BYTES));
                CHECK(!Net_SendBlob(sides[0].net, blobPeer, gBlobSource, BLOB_BYTES)); // one at a time
                blobSent = true;
                blobAfter = sentDown + 1u;
            }
        }
        if (sentUp < total)
        {
            u32 size = MakeMessage(message, 1u, sentUp++);
            for (u32 i = 1; i < 4; i++) CHECK(Net_Send(sides[i].net, 0, NetChannel_Reliable, message, size));
        }
        u32 size = MakeMessage(message, 0u, unreliable++);
        for (u32 i = 1; i < 4; i++) Net_Send(sides[i].net, 0, NetChannel_Unreliable, message, size);
        Step(sides, 4, 16u);
        bool done = sides[1].blobs == 1u && sentUp == total && sentDown == total;
        for (u32 p = 0; p < 3; p++) done = done && sides[0].nextReliable[p] == total && sides[1 + p].nextReliable[0] == total;
        if (done && step > 700u) break;
    }
    for (u32 p = 0; p < 3; p++) CHECK(sides[0].nextReliable[p] == total);
    for (u32 i = 1; i < 4; i++) CHECK(sides[i].nextReliable[0] == total);
    CHECK(sides[1].blobs == 1u);
    CHECK(sides[1].blobAt == blobAfter); // between the messages sent before and after it
    CHECK(sides[0].unreliable > 100u);
    for (u32 i = 0; i < 4; i++) CHECK(!sides[i].broken && sides[i].disconnects == 0u);
    NetStats stats = Net_GetStats(sides[1].net, 0);
    CHECK(stats.pingMs > 20.0f && stats.pingMs < 400.0f);
    SDL_Log("loss %.0f%% jitter %u ms: %u packets, %u dropped, ping %.0f ms, measured loss %.0f%%, %llu ms virtual",
            loss * 100.0f, jitter, gNumSent, gNumLost, stats.pingMs, stats.loss * 100.0f, (unsigned long long)gNow);

    // leaving, then a silent one
    Net_Disconnect(sides[2].net, 0, NetReason_Quit, gNow);
    gLoss = 0.0f;
    gCut[3] = true;
    Run(sides, 4, NET_TIMEOUT_MS + 1000u);
    CHECK(sides[0].disconnects == 2u);
    CHECK(sides[3].disconnects == 1u && sides[3].lastReason == NetReason_Timeout);
    CHECK(sides[1].disconnects == 0u && Net_Connected(sides[1].net, 0)); // the keepalive holds
    FreeSides(sides, 4);
}

static void TestRefused(void)
{
    ResetNetwork(0.0f, 0.0f, 5u, 0u);
    Side sides[3] = { 0 };
    sides[0].net = MakeNet(0, true, 1);
    sides[1].net = MakeNet(1, false, 1);
    sides[2].net = MakeNet(2, false, 1);
    Net_Connect(sides[1].net, NodeAddr(0), "one", gNow);
    Run(sides, 3, 500u);
    Net_Connect(sides[2].net, NodeAddr(0), "two", gNow);
    Run(sides, 3, 500u);
    CHECK(Net_Connected(sides[1].net, 0));
    CHECK(sides[2].disconnects == 1u && sides[2].lastReason == NetReason_Full);

    // nobody there
    gCut[0] = true;
    Net_Connect(sides[2].net, NodeAddr(0), "two", gNow);
    Run(sides, 3, 9000u);
    CHECK(sides[2].disconnects == 2u && sides[2].lastReason == NetReason_Timeout);
    FreeSides(sides, 3);
}

// random bytes, with and without a valid looking start, from known and unknown addresses
static void TestGarbage(void)
{
    ResetNetwork(0.0f, 0.0f, 1u, 0u);
    Side sides[2] = { 0 };
    sides[0].net = MakeNet(0, true, 4);
    sides[1].net = MakeNet(1, false, 1);
    Net_Connect(sides[1].net, NodeAddr(0), "one", gNow);
    Run(sides, 2, 500u);
    CHECK(sides[0].connects == 1u);
    u32 magic = 0x474E4543u ^ NET_PROTOCOL_VERSION;
    for (u32 i = 0; i < 20000u; i++)
    {
        u8 data[NET_MAX_PACKET];
        u32 size = 1u + (u32)(Random01() * (f32)(NET_MAX_PACKET - 1u));
        for (u32 b = 0; b < size; b++) data[b] = (u8)(Random01() * 256.0f);
        if ((i & 1u) && size >= 5u) { SDL_memcpy(data, &magic, 4u); data[4] = (u8)(i % 8u); }
        u32 from = (i & 2u) ? 5u : (i % 4u < 2u ? 0u : 1u); // a stranger, or spoofing one of the two
        Enqueue(from, from == 0u ? 1u : 0u, data, size);
        if (i % 64u == 0u) Step(sides, 2, 16u);
    }
    Run(sides, 2, 1500u);
    CHECK(sides[0].connects == 1u && sides[0].disconnects == 0u && sides[1].disconnects == 0u);
    CHECK(!sides[0].broken && !sides[1].broken);
    FreeSides(sides, 2);
}

static void TestSockets(void)
{
    NetAddr addr;
    CHECK(NetAddr_Parse("192.168.1.20:4000", 1u, &addr) && addr.ip == 0xC0A80114u && addr.port == 4000u);
    CHECK(NetAddr_Parse("localhost", 7u, &addr) && addr.ip == 0x7F000001u && addr.port == 7u);
    CHECK(!NetAddr_Parse("1.2.3", 1u, &addr) && !NetAddr_Parse("1.2.3.256", 1u, &addr) && !NetAddr_Parse("1.2.3.4:0", 1u, &addr));
    CHECK(!NetAddr_Parse("1.2.3.4x", 1u, &addr) && !NetAddr_Parse("", 1u, &addr) && !NetAddr_Parse("host.name", 1u, &addr));

    NetTransport server, client;
    u16 port = 47123u;
    CHECK(NetSocket_Open(&server, port));
    CHECK(NetSocket_Open(&client, 0u));
    Side sides[2] = { 0 };
    sides[0].net = Net_Create(SDL_aligned_alloc(16, Net_MemorySize()), server, true, 4);
    sides[1].net = Net_Create(SDL_aligned_alloc(16, Net_MemorySize()), client, false, 1);
    Net_SetBlobBuffer(sides[1].net, gBlobTarget, BLOB_BYTES);
    CHECK(NetAddr_Parse("127.0.0.1", port, &addr));
    Net_Connect(sides[1].net, addr, "socket", SDL_GetTicks());
    bool blobSent = false;
    u64 start = SDL_GetTicks();
    while (SDL_GetTicks() - start < 8000u && sides[1].blobs == 0u)
    {
        for (u32 i = 0; i < 2; i++) Net_Update(sides[i].net, SDL_GetTicks(), OnEvent, &sides[i]);
        if (!blobSent && sides[0].connects) blobSent = Net_SendBlob(sides[0].net, 0, gBlobSource, BLOB_BYTES);
        for (u32 i = 0; i < 2; i++) Net_Flush(sides[i].net, SDL_GetTicks());
        SDL_Delay(4);
    }
    CHECK(sides[1].blobs == 1u && !sides[1].broken);

    // a search finds the server
    NetTransport search;
    NetFound found = { 0 };
    CHECK(NetSocket_Open(&search, 0u));
    Net_SetName(sides[0].net, "host name");
    NetAddr local = { 0x7F000001u, port, 0 };
    Net_Discover(&search, local);
    bool answered = false;
    for (u32 i = 0; i < 200u && !answered; i++)
    {
        Net_Update(sides[0].net, SDL_GetTicks(), OnEvent, &sides[0]);
        answered = Net_PollDiscovery(&search, &found);
        SDL_Delay(4);
    }
    CHECK(answered && SDL_strcmp(found.name, "host name") == 0 && found.players == 2u && found.addr.port == port);
    search.close(search.handle);
    NetAddr mine;
    CHECK(NetSocket_LocalAddress(local, &mine) && mine.ip == 0x7F000001u);

    SDL_Log("sockets: %u KB in %llu ms", BLOB_BYTES / 1024u, (unsigned long long)(SDL_GetTicks() - start));
    FreeSides(sides, 2);
}

//------------------------------------------------------------------------
// hole punching: the real relay transport of a host and a player over a fake network with a fake relay that answers
// like Server/relay.py. no sockets, but the real clock

#define P_RELAY 0u
#define P_QUEUE 1024u

typedef struct PunchPacket_ { u32 to, from, size; bool used; u64 order; u8 data[NET_MAX_PACKET + 16u]; } PunchPacket;

static PunchPacket gPunch[P_QUEUE];
static u64  gPunchOrder;
static bool gDirectBlocked;          // the routers let nothing through between the two
static u32  gRelayed;                // payload datagrams that went through the relay
static const u8 gToken[8] = { 't', 'o', 'k', 'e', 'n', '1', '2', '3' };

static NetAddr PunchAddr(u32 node) { return (NetAddr){ 0x0A000100u + node, (u16)(2000u + node), 0 }; }

static void PunchPut(u32 from, u32 to, const void* data, u32 size)
{
    for (u32 i = 0; i < P_QUEUE; i++)
    {
        PunchPacket* p = &gPunch[i];
        if (p->used) continue;
        *p = (PunchPacket){ to, from, size, true, ++gPunchOrder, { 0 } };
        SDL_memcpy(p->data, data, size);
        return;
    }
}

static void RelayReply(u32 to, u8 type, const void* body, u32 size)
{
    u8 packet[NET_MAX_PACKET + 16u] = { 'C', 'R', 'L', '1', type };
    SDL_memcpy(packet + 5, body, size);
    PunchPut(P_RELAY, to, packet, size + 5u);
}

static void RelayIntroduce(u32 to, u8 id, u32 other)
{
    NetAddr a = PunchAddr(other);
    u8 body[15] = { id, (u8)(a.ip >> 24), (u8)(a.ip >> 16), (u8)(a.ip >> 8), (u8)a.ip, (u8)(a.port >> 8), (u8)a.port };
    SDL_memcpy(body + 7, gToken, 8u);
    RelayReply(to, 11u, body, sizeof(body));
}

// node 1 hosts, node 2 is its player 1
static void FakeRelay(u32 from, const u8* data, u32 size)
{
    u8 type = data[4];
    if (type == 0u) RelayReply(from, 1u, "cookie12", 8u);
    else if (type == 2u) RelayReply(from, 3u, "PUNCH ROOM", 10u);
    else if (type == 4u)
    {
        u8 id = 1u;
        RelayReply(from, 5u, &id, 1u);
        RelayIntroduce(from, 0u, 1u);
        RelayIntroduce(1u, 1u, from);
    }
    else if (type == 7u) { u8 body[NET_MAX_PACKET + 16u] = { 1u }; SDL_memcpy(body + 1, data + 5, size - 5u); RelayReply(1u, 9u, body, size - 4u); gRelayed++; }
    else if (type == 8u) { RelayReply(2u, 7u, data + 6, size - 6u); gRelayed++; }
}

static bool PunchSend(u64 handle, NetAddr to, const void* data, u32 size)
{
    u32 from = (u32)handle;
    if (to.ip == PunchAddr(P_RELAY).ip) FakeRelay(from, (const u8*)data, size);
    else if (!gDirectBlocked)
        for (u32 node = 1; node <= 2u; node++)
            if (to.ip == PunchAddr(node).ip && to.port == PunchAddr(node).port) PunchPut(from, node, data, size);
    return true;
}

static s32 PunchRecv(u64 handle, NetAddr* from, void* data, u32 capacity)
{
    PunchPacket* best = NULL;
    for (u32 i = 0; i < P_QUEUE; i++)
        if (gPunch[i].used && gPunch[i].to == (u32)handle && (!best || gPunch[i].order < best->order)) best = &gPunch[i];
    if (!best) return 0;
    best->used = false;
    *from = PunchAddr(best->from);
    SDL_memcpy(data, best->data, Minu32(best->size, capacity));
    return (s32)best->size;
}

static void PunchRun(Side* sides, u32 ms)
{
    u64 start = SDL_GetTicks();
    while (SDL_GetTicks() - start < ms)
    {
        for (u32 i = 0; i < 2u; i++) Net_Update(sides[i].net, SDL_GetTicks(), OnEvent, &sides[i]);
        for (u32 i = 0; i < 2u; i++) Net_Flush(sides[i].net, SDL_GetTicks());
        SDL_Delay(8);
    }
}

// a reliable message in each direction arrives
static void PunchTalk(Side* sides, u32* number)
{
    u8 message[NET_MAX_MESSAGE];
    u32 size = MakeMessage(message, 1u, *number);
    CHECK(Net_Send(sides[0].net, 0, NetChannel_Reliable, message, size));
    CHECK(Net_Send(sides[1].net, 0, NetChannel_Reliable, message, size));
    (*number)++;
    PunchRun(sides, 600u);
    CHECK(sides[0].nextReliable[0] == *number && sides[1].nextReliable[0] == *number);
}

static void TestPunch(bool blockedFirst)
{
    SDL_memset(gPunch, 0, sizeof(gPunch));
    gDirectBlocked = blockedFirst;
    void* memory[2];
    Side sides[2] = { 0 };
    for (u32 i = 0; i < 2u; i++)
    {
        memory[i] = SDL_aligned_alloc(16, NetRelay_MemorySize());
        NetTransport udp = { PunchSend, PunchRecv, NULL, i + 1u };
        NetTransport relay = NetRelay_Wrap(memory[i], udp, PunchAddr(P_RELAY), i == 0u, "punch room", NULL);
        sides[i].net = Net_Create(SDL_aligned_alloc(16, Net_MemorySize()), relay, i == 0u, i ? 1u : 3u);
    }
    const NetRelay* host = (const NetRelay*)memory[0];
    const NetRelay* player = (const NetRelay*)memory[1];
    CHECK(Net_Connect(sides[1].net, NetRelay_HostAddress(), "punch", SDL_GetTicks()));
    PunchRun(sides, 1500u);
    CHECK(sides[0].connects == 1u && sides[1].connects == 1u);
    u32 number = 0u;

    if (blockedFirst)
    {
        CHECK(NetRelay_DirectPeers(host) == 0u && NetRelay_DirectPeers(player) == 0u);
        PunchTalk(sides, &number);
        CHECK(gRelayed > 0u);
        gDirectBlocked = false;
        PunchRun(sides, 5500u); // the slow retries
    }
    CHECK(NetRelay_DirectPeers(host) == 1u && NetRelay_DirectPeers(player) == 1u);
    u32 relayed = gRelayed;
    PunchTalk(sides, &number);
    CHECK(gRelayed == relayed);

    // a punch with a wrong token changes nothing
    u8 forged[13] = { 'C', 'R', 'L', '1', 12u, 'w', 'r', 'o', 'n', 'g' };
    PunchPut(2u, 1u, forged, sizeof(forged));
    PunchTalk(sides, &number);
    CHECK(gRelayed == relayed && NetRelay_DirectPeers(host) == 1u);

    // the hole closes: back through the relay, the connection stays
    gDirectBlocked = true;
    PunchRun(sides, 4500u);
    CHECK(NetRelay_DirectPeers(host) == 0u && NetRelay_DirectPeers(player) == 0u);
    PunchTalk(sides, &number);
    CHECK(gRelayed > relayed);
    CHECK(sides[0].disconnects == 0u && sides[1].disconnects == 0u && !sides[0].broken && !sides[1].broken);

    FreeSides(sides, 2);
    for (u32 i = 0; i < 2u; i++) SDL_aligned_free(memory[i]);
}

// a locked host and the room list, with hand made relay answers
static u8  gSent[128];
static u32 gSentSize;
static u8  gReply[NET_MAX_PACKET];
static u32 gReplySize, gReplyFrom;

static bool OneSend(u64 handle, NetAddr to, const void* data, u32 size)
{
    (void)handle; (void)to;
    gSentSize = Minu32(size, sizeof(gSent));
    SDL_memcpy(gSent, data, gSentSize);
    return true;
}

static s32 OneRecv(u64 handle, NetAddr* from, void* data, u32 capacity)
{
    (void)handle;
    u32 size = Minu32(gReplySize, capacity);
    if (!size) return 0;
    *from = PunchAddr(gReplyFrom);
    SDL_memcpy(data, gReply, size);
    gReplySize = 0u;
    return (s32)size;
}

static void Answer(u32 from, u8 type, const void* body, u32 size)
{
    SDL_memcpy(gReply, "CRL1", 4u);
    gReply[4] = type;
    SDL_memcpy(gReply + 5, body, size);
    gReplySize = size + 5u;
    gReplyFrom = from;
}

static void TestLocked(void)
{
    NetTransport udp = { OneSend, OneRecv, NULL, 0u };
    NetAddr from;
    u8 data[NET_MAX_PACKET];
    void* memory = SDL_aligned_alloc(16, NetRelay_MemorySize());

    // a relay that knows no passwords answers as to an open room: the host must not take that
    NetTransport host = NetRelay_Wrap(memory, udp, PunchAddr(P_RELAY), true, "den", "secret");
    Answer(P_RELAY, 3u, "DEN", 3u);
    host.recv(host.handle, &from, data, sizeof(data));
    CHECK(NetRelay_State((const NetRelay*)memory) == NetRelay_OldServer && gSent[4] == 10u); // and leaves

    host = NetRelay_Wrap(memory, udp, PunchAddr(P_RELAY), true, "DEN", "secret");
    Answer(P_RELAY, 17u, "DEN", 3u);
    host.recv(host.handle, &from, data, sizeof(data));
    CHECK(NetRelay_State((const NetRelay*)memory) == NetRelay_Ready);
    // nothing gets to a locked host past the relay
    gReplySize = 20u;
    gReplyFrom = 2u;
    SDL_memset(gReply, 7, gReplySize);
    CHECK(host.recv(host.handle, &from, data, sizeof(data)) == 0);
    for (u32 i = 0; i + 6u <= gSentSize; i++) CHECK(SDL_memcmp(gSent + i, "secret", 6u) != 0);
    SDL_aligned_free(memory);

    // the room list: names and sizes from the network are checked
    NetRoomQuery query = { 0 };
    static NetRoom rooms[NET_ROOMS_MAX];
    u32 count = 99u, total = 0u;
    u8 list[3u + 3u * 29u] = { 0, 3, 3 };
    SDL_memcpy(list + 3, "DEN", 3u);
    list[3 + 24] = 2; list[3 + 25] = 4; list[3 + 26] = 1; list[3 + 28] = 11;
    SDL_memcpy(list + 3 + 29, "\n\nbad", 5u);                    // no name: left out
    SDL_memset(list + 3 + 58, 'A', 24u);                           // not terminated: too long, left out
    Answer(P_RELAY, 16u, list, sizeof(list));
    CHECK(NetRelay_PollRooms(&udp, PunchAddr(P_RELAY), &query, rooms, &count, &total));
    CHECK(count == 1u && total == 3u && rooms[0].locked && rooms[0].players == 2u && rooms[0].version == 11u);
    Answer(P_RELAY, 16u, list, sizeof(list) - 1u);                 // cut short
    CHECK(!NetRelay_PollRooms(&udp, PunchAddr(P_RELAY), &query, rooms, &count, &total));
    Answer(2u, 16u, list, sizeof(list));                           // not from the relay
    CHECK(!NetRelay_PollRooms(&udp, PunchAddr(P_RELAY), &query, rooms, &count, &total));
}

// a host and a player that only know the relay and a code. only with the argument "relay": it starts
// Server/relay.py on this machine for the length of the test
static void TestRelay(void)
{
    const char* args[] = { "python", "Server/relay.py", "--port", "47124", NULL };
    SDL_Process* process = SDL_CreateProcess(args, false);
    CHECK(process != NULL);
    if (!process) return;
    SDL_Delay(1000);

    NetAddr relay = { 0x7F000001u, 47124u, 0 };
    NetTransport udp[3];
    void* memory[3];
    for (u32 i = 0; i < 3u; i++)
    {
        CHECK(NetSocket_Open(&udp[i], 0u));
        memory[i] = SDL_aligned_alloc(16, NetRelay_MemorySize());
    }
    Side sides[3] = { 0 };
    sides[0].net = Net_Create(SDL_aligned_alloc(16, Net_MemorySize()), NetRelay_Wrap(memory[0], udp[0], relay, true, "TEST ROOM", "secret"), true, 3);
    const NetRelay* host = (const NetRelay*)memory[0];
    for (u64 start = SDL_GetTicks(); SDL_GetTicks() - start < 4000u && NetRelay_State(host) != NetRelay_Ready; SDL_Delay(4))
        Net_Update(sides[0].net, SDL_GetTicks(), OnEvent, &sides[0]);
    char room[NET_ROOM_LENGTH];
    CHECK(NetRelay_State(host) == NetRelay_Ready && SDL_strcmp(NetRelay_Room(host), "TEST ROOM") == 0);
    CHECK(NetRelay_ParseRoom("  test   room ", room) && SDL_strcmp(room, "TEST ROOM") == 0);
    CHECK(!NetRelay_ParseRoom("ab", room) && !NetRelay_ParseRoom("a name that is far too long for it", room));
    CHECK(NetRelay_ParseRoom("test room", room));

    sides[1].net = Net_Create(SDL_aligned_alloc(16, Net_MemorySize()), NetRelay_Wrap(memory[1], udp[1], relay, false, room, "secret"), false, 1);
    sides[2].net = Net_Create(SDL_aligned_alloc(16, Net_MemorySize()), NetRelay_Wrap(memory[2], udp[2], relay, false, room, "wrong"), false, 1);
    Net_SetBlobBuffer(sides[1].net, gBlobTarget, BLOB_BYTES);
    Net_Connect(sides[1].net, NetRelay_HostAddress(), "relayed", SDL_GetTicks());
    Net_Connect(sides[2].net, NetRelay_HostAddress(), "lost", SDL_GetTicks());
    bool blobSent = false;
    u64 start = SDL_GetTicks();
    while (SDL_GetTicks() - start < 15000u && sides[1].blobs == 0u)
    {
        for (u32 i = 0; i < 3; i++) Net_Update(sides[i].net, SDL_GetTicks(), OnEvent, &sides[i]);
        if (!blobSent && sides[0].connects) blobSent = Net_SendBlob(sides[0].net, 0, gBlobSource, BLOB_BYTES);
        for (u32 i = 0; i < 3; i++) Net_Flush(sides[i].net, SDL_GetTicks());
        SDL_Delay(4);
    }
    CHECK(sides[0].connects == 1u && sides[1].blobs == 1u && !sides[1].broken);
    CHECK(NetRelay_State((const NetRelay*)memory[2]) == NetRelay_Password);

    // the room is listed as locked
    NetTransport list;
    CHECK(NetSocket_Open(&list, 0u));
    NetRoomQuery query = { 0 };
    NetRoom rooms[NET_ROOMS_MAX];
    u32 count = 0u, total = 0u;
    NetRelay_AskRooms(&list, relay, &query);
    bool listed = false;
    for (u32 i = 0; i < 500u && !listed; i++, SDL_Delay(4)) listed = NetRelay_PollRooms(&list, relay, &query, rooms, &count, &total);
    CHECK(listed && count == 1u && total == 1u && rooms[0].locked && rooms[0].version == NET_PROTOCOL_VERSION);
    CHECK(SDL_strcmp(rooms[0].name, "TEST ROOM") == 0);
    list.close(list.handle);
    SDL_Log("relay: %u KB in %llu ms", BLOB_BYTES / 1024u, (unsigned long long)(SDL_GetTicks() - start));
    FreeSides(sides, 3);
    for (u32 i = 0; i < 3u; i++) SDL_aligned_free(memory[i]);
    SDL_KillProcess(process, true);
    SDL_DestroyProcess(process);
}

// known values, then every length up to 199 against python's hashlib, over the path this CPU takes and the plain one
void sha256_process(u32 state[8], const u8 data[], u32 length);

static void TestSha256(void)
{
    static const u8 abc[32] = { 0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad };
    static const u8 chain[32] = { 0x7c,0x55,0x35,0x9b,0x2b,0x4c,0xda,0x02,0xdb,0xee,0xa0,0xa6,0x26,0xd9,0x70,0xfa,0x43,0xf1,0x5d,0x13,0x37,0x87,0x3f,0x89,0x4b,0x11,0x41,0xe7,0x98,0x79,0xe5,0x45 };
    u8 hash[32], in[32 + 200];
    Sha256("abc", 3u, hash);
    CHECK(SDL_memcmp(hash, abc, 32) == 0);
    u32 have = 0u;
    for (u32 n = 0; n < 200u; n++)
    {
        for (u32 i = 0; i < n; i++) in[have + i] = (u8)(i * 7u + n);
        Sha256(in, have + n, hash);
        SDL_memcpy(in, hash, 32);
        have = 32u;
    }
    CHECK(SDL_memcmp(hash, chain, 32) == 0);

    u32 state[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    u8 block[64] = { 'a', 'b', 'c', 0x80 };
    block[63] = 24u;
    sha256_process(state, block, 64u);
    CHECK(state[0] == 0xba7816bfu && state[7] == 0xf20015adu);
    SDL_Log("sha256: %s", Sha256_Hardware() ? "CPU instructions" : "plain C");
}

int main(int argc, char** argv)
{
    for (u32 i = 0; i < BLOB_BYTES; i++) gBlobSource[i] = (u8)(i * 31u + (i >> 11));
    TestTraffic(0.0f, 0u);
    TestTraffic(0.05f, 60u);
    TestTraffic(0.25f, 120u);
    TestRefused();
    TestGarbage();
    TestSha256();
    TestSockets();
    TestPunch(false);
    TestPunch(true);
    TestLocked();
    if (argc > 1 && SDL_strcmp(argv[1], "relay") == 0) TestRelay();
    SDL_Log("%d checks, %d failures", gChecks, gFailures);
    return gFailures ? 1 : 0;
}
