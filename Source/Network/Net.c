// connections over datagrams, see Include/Network.h and Source/Game/docs/net-protocol.md
#include "Include/Network.h"
#include "Include/Platform.h"

#include <SDL3/SDL_stdinc.h>

#define NET_MAGIC           (0x474E4543u ^ NET_PROTOCOL_VERSION) // 'CENG'
#define HEADER_BYTES        5u          // magic, type
#define DATA_HEADER_BYTES   (HEADER_BYTES + 8u + 2u + 2u + 4u)
#define WINDOW              256u        // reliable messages in flight, a power of two
#define HISTORY             256u        // sent packets that can still be acked
#define IDS_PER_PACKET      24u
#define RING_BYTES          (256u * 1024u) // reliable backlog per peer
#define UNRELIABLE_BYTES    (8u * 1024u)
#define PENDING_MAX         8u
#define BLOB_CHUNK          NET_MAX_MESSAGE
#define SEND_BYTES_PER_SEC  (2u * 1024u * 1024u)
#define SEND_BURST          (128u * 1024u)
#define PACKETS_PER_FLUSH   24u
#define RECV_PER_SECOND     2000u       // packets of one peer
#define CONNECTS_PER_SECOND 40u
#define KEEPALIVE_MS        200u
#define CONNECT_RESEND_MS   250u
#define CONNECT_TIMEOUT_MS  8000u
#define CONNECT_BYTES       64u         // padded, a reply is never larger than the request
#define INFO_BYTES          (HEADER_BYTES + NET_NAME_LENGTH + 2u)
#define BLOB_MARKER         0xFFFFu

#define MSG_RELIABLE   1u
#define MSG_BLOB_BEGIN 2u
#define MSG_BLOB_CHUNK 4u

typedef enum PacketType_
{
    Packet_Connect, Packet_Challenge, Packet_Response, Packet_Accept, Packet_Deny, Packet_Data, Packet_Disconnect,
    Packet_Discover, Packet_Info,
    Packet_Count
} PacketType;

typedef enum PeerState_ { Peer_Free, Peer_Connecting, Peer_Responding, Peer_Connected } PeerState;

typedef struct Slot_
{
    u64  lastSent;
    u16  id, size;
    u8   flags;
    bool used;
    u8   data[NET_MAX_MESSAGE];
} Slot;

typedef struct SentPacket_
{
    u64  time;
    u16  seq;
    u16  numIds;
    bool used, acked;
    u16  ids[IDS_PER_PACKET];
} SentPacket;

typedef struct Peer_
{
    u32     state;
    NetAddr addr;
    u64     token, clientSalt, hostSalt;
    bool    failed;              // dropped by the next update
    u64     lastRecv, lastSend, startTime, lastResend;
    char    name[NET_NAME_LENGTH];

    // packets
    u16  sendSeq, recvSeq;
    u32  recvBits;
    bool hasRecv;
    u32  unacked;                // packets received since something was last sent
    SentPacket history[HISTORY];

    // reliable out: ring (backlog) -> window -> packets
    u16  nextSendId, oldestId;
    Slot window[WINDOW];
    u8   ring[RING_BYTES];
    u32  ringRead, ringWrite;    // total bytes, the offset is modulo RING_BYTES
    const u8* blob;
    u32  blobSize, blobSent;
    bool blobQueued, blobStarted, blobHeader;

    // reliable in
    u16  nextRecvId;
    Slot inbox[WINDOW];
    u32  blobExpected, blobReceived;
    bool blobArriving;

    // unreliable out, sent with the next flush
    u8   unreliable[UNRELIABLE_BYTES];
    u32  unreliableSize;

    f32  budget;
    u64  budgetTime;
    u32  recvCount;
    u64  recvWindow;

    // stats
    f32  rtt;
    f32  loss;
    u32  bytesIn, bytesOut, rateIn, rateOut;
    u64  statTime;
} Peer;

typedef struct Pending_
{
    NetAddr addr;
    u64     clientSalt, hostSalt, time;
    bool    used;
} Pending;

struct Net_
{
    NetTransport transport;
    bool    server;
    u32     maxPeers;
    char    name[NET_NAME_LENGTH];
    u8*     blobBuffer;
    u32     blobCapacity;
    u64     connectWindow;
    u32     connectCount;
    Pending pending[PENDING_MAX];
    Peer    peers[NET_MAX_PEERS];
};

//------------------------------------------------------------------------
// bytes. every read is checked, a failed reader stays failed

typedef struct Reader_ { const u8* data; u32 size, pos; bool failed; } Reader;
typedef struct Writer_ { u8 data[NET_MAX_PACKET]; u32 size; } Writer;

static const void* Take(Reader* r, u32 size)
{
    if (r->failed || size > r->size - r->pos) { r->failed = true; return NULL; }
    const void* at = r->data + r->pos;
    r->pos += size;
    return at;
}

static u8  Read8(Reader* r)  { const u8* p = Take(r, 1u); return p ? *p : 0u; }
static u16 Read16(Reader* r) { u16 v = 0u; const void* p = Take(r, 2u); if (p) SDL_memcpy(&v, p, 2u); return v; }
static u32 Read32(Reader* r) { u32 v = 0u; const void* p = Take(r, 4u); if (p) SDL_memcpy(&v, p, 4u); return v; }
static u64 Read64(Reader* r) { u64 v = 0u; const void* p = Take(r, 8u); if (p) SDL_memcpy(&v, p, 8u); return v; }

// the callers size what they write below NET_MAX_PACKET
static void Write(Writer* w, const void* src, u32 size) { SDL_memcpy(w->data + w->size, src, size); w->size += size; }
static void Write8(Writer* w, u8 v)   { Write(w, &v, 1u); }
static void Write16(Writer* w, u16 v) { Write(w, &v, 2u); }
static void Write32(Writer* w, u32 v) { Write(w, &v, 4u); }
static void Write64(Writer* w, u64 v) { Write(w, &v, 8u); }

static void Begin(Writer* w, PacketType type)
{
    w->size = 0u;
    Write32(w, NET_MAGIC);
    Write8(w, (u8)type);
}

static void Transmit(Net* net, NetAddr to, const Writer* w)
{
    net->transport.send(net->transport.handle, to, w->data, w->size);
}

static u64 Salt(void)
{
    u64 salt = ((u64)SDL_rand_bits() << 32) | SDL_rand_bits();
    return salt ? salt : 1u;
}

static bool SameAddr(NetAddr a, NetAddr b) { return a.ip == b.ip && a.port == b.port; }

static bool SeqNewer(u16 a, u16 b) { return (u16)(a - b) != 0u && (u16)(a - b) < 32768u; }

//------------------------------------------------------------------------
// peers

static void ResetPeer(Peer* p)
{
    SDL_memset(p, 0, sizeof(*p));
}

static void StartPeer(Peer* p, NetAddr addr, u64 now)
{
    ResetPeer(p);
    p->addr = addr;
    p->lastRecv = p->startTime = p->statTime = p->budgetTime = p->recvWindow = now;
    p->budget = (f32)SEND_BURST;
    p->rtt = 100.0f;
    p->sendSeq = 1u; // an ack of 0 from a side that received nothing yet names no packet
}

static void Emit(NetEventFn onEvent, void* user, NetEvent event)
{
    if (onEvent) onEvent(user, &event);
}

static void SendDisconnect(Net* net, const Peer* p, NetReason reason)
{
    Writer w;
    Begin(&w, Packet_Disconnect);
    Write64(&w, p->token);
    Write8(&w, (u8)reason);
    for (u32 i = 0; i < 3u; i++) Transmit(net, p->addr, &w);
}

static void Drop(Net* net, u32 index, u32 reason, NetEventFn onEvent, void* user)
{
    Peer* p = &net->peers[index];
    if (p->state == Peer_Free) return;
    char name[NET_NAME_LENGTH];
    SDL_strlcpy(name, p->name, sizeof(name));
    ResetPeer(p);
    Emit(onEvent, user, (NetEvent){ .type = NetEvent_Disconnected, .peer = index, .reason = reason, .name = name });
}

u64 Net_MemorySize(void) { return sizeof(Net); }

Net* Net_Create(void* memory, NetTransport transport, bool server, u32 maxPeers)
{
    if (!memory || !transport.send || !transport.recv) { AX_WARN("net needs memory and a transport"); return NULL; }
    Net* net = (Net*)memory;
    SDL_memset(net, 0, sizeof(*net));
    net->transport = transport;
    net->server = server;
    net->maxPeers = server ? Minu32(maxPeers, NET_MAX_PEERS) : 1u;
    return net;
}

void Net_SetBlobBuffer(Net* net, void* buffer, u32 capacity)
{
    net->blobBuffer = (u8*)buffer;
    net->blobCapacity = capacity;
}

bool Net_Connect(Net* net, NetAddr server, const char* name, u64 nowMs)
{
    if (net->server) { AX_WARN("a server does not connect"); return false; }
    Peer* p = &net->peers[0];
    StartPeer(p, server, nowMs);
    p->state = Peer_Connecting;
    p->clientSalt = Salt();
    p->lastResend = 0u;
    SDL_strlcpy(p->name, name ? name : "Player", sizeof(p->name));
    return true;
}

bool Net_Connected(const Net* net, u32 peer) { return peer < net->maxPeers && net->peers[peer].state == Peer_Connected; }
bool Net_Connecting(const Net* net) { return !net->server && (net->peers[0].state == Peer_Connecting || net->peers[0].state == Peer_Responding); }
const char* Net_PeerName(const Net* net, u32 peer) { return peer < net->maxPeers ? net->peers[peer].name : ""; }

NetStats Net_GetStats(const Net* net, u32 peer)
{
    if (peer >= net->maxPeers) return (NetStats){ 0 };
    const Peer* p = &net->peers[peer];
    return (NetStats){ p->rtt, p->loss, p->rateIn, p->rateOut };
}

const char* Net_ReasonText(u32 reason)
{
    static const char* const text[NetReason_Count] = {
        "left the game", "timed out", "the game is full", "other version of the game", "connection error"
    };
    return text[reason < NetReason_Count ? reason : NetReason_Error];
}

void Net_Disconnect(Net* net, u32 peer, NetReason reason, u64 nowMs)
{
    (void)nowMs;
    if (peer >= net->maxPeers || net->peers[peer].state == Peer_Free) return;
    if (net->peers[peer].state == Peer_Connected) SendDisconnect(net, &net->peers[peer], reason);
    ResetPeer(&net->peers[peer]);
}

void Net_Destroy(Net* net, u64 nowMs)
{
    if (!net) return;
    for (u32 i = 0; i < net->maxPeers; i++) Net_Disconnect(net, i, NetReason_Quit, nowMs);
    if (net->transport.close) net->transport.close(net->transport.handle);
    net->transport.close = NULL;
}

//------------------------------------------------------------------------
// queueing

static void RingCopyIn(Peer* p, const void* src, u32 size)
{
    u32 at = p->ringWrite % RING_BYTES;
    u32 first = Minu32(size, RING_BYTES - at);
    SDL_memcpy(p->ring + at, src, first);
    SDL_memcpy(p->ring, (const u8*)src + first, size - first);
    p->ringWrite += size;
}

static void RingCopyOut(Peer* p, void* dst, u32 size)
{
    u32 at = p->ringRead % RING_BYTES;
    u32 first = Minu32(size, RING_BYTES - at);
    SDL_memcpy(dst, p->ring + at, first);
    SDL_memcpy((u8*)dst + first, p->ring, size - first);
    p->ringRead += size;
}

static u32 RingFree(const Peer* p) { return RING_BYTES - (p->ringWrite - p->ringRead); }

bool Net_Send(Net* net, u32 peer, NetChannel channel, const void* data, u32 size)
{
    if (!Net_Connected(net, peer)) return false;
    if (size == 0u || size > NET_MAX_MESSAGE) { AX_WARN("message of %u bytes cannot be sent", size); return false; }
    Peer* p = &net->peers[peer];
    u16 length = (u16)size;
    if (channel == NetChannel_Unreliable)
    {
        if (p->unreliableSize + 2u + size > UNRELIABLE_BYTES) return false; // the newest state can wait a frame
        SDL_memcpy(p->unreliable + p->unreliableSize, &length, 2u);
        SDL_memcpy(p->unreliable + p->unreliableSize + 2u, data, size);
        p->unreliableSize += 2u + size;
        return true;
    }
    if (RingFree(p) < 2u + size)
    {
        AX_WARN("reliable queue of peer %u is full, disconnected", peer);
        SendDisconnect(net, p, NetReason_Error);
        p->failed = true;
        return false;
    }
    RingCopyIn(p, &length, 2u);
    RingCopyIn(p, data, size);
    return true;
}

bool Net_SendBlob(Net* net, u32 peer, const void* data, u32 size)
{
    if (!Net_Connected(net, peer)) return false;
    Peer* p = &net->peers[peer];
    if (p->blobQueued || size == 0u || size > NET_MAX_BLOB || RingFree(p) < 2u) { AX_WARN("blob of %u bytes refused", size); return false; }
    u16 marker = BLOB_MARKER;
    RingCopyIn(p, &marker, 2u);
    p->blob = (const u8*)data;
    p->blobSize = size;
    p->blobSent = 0u;
    p->blobQueued = true;
    p->blobStarted = p->blobHeader = false;
    return true;
}

bool Net_BlobPending(const Net* net, u32 peer) { return Net_Connected(net, peer) && net->peers[peer].blobQueued; }

bool Net_BlobProgress(const Net* net, u32* received, u32* total)
{
    const Peer* p = &net->peers[0];
    if (!p->blobArriving) return false;
    *received = p->blobReceived;
    *total = p->blobExpected;
    return true;
}

// moves the backlog into the free part of the window
static void FillWindow(Peer* p)
{
    while ((u16)(p->nextSendId - p->oldestId) < WINDOW)
    {
        Slot* slot = &p->window[p->nextSendId % WINDOW];
        if (p->blobStarted)
        {
            if (!p->blobHeader)
            {
                slot->flags = MSG_RELIABLE | MSG_BLOB_BEGIN;
                slot->size = 4u;
                SDL_memcpy(slot->data, &p->blobSize, 4u);
                p->blobHeader = true;
            }
            else
            {
                u32 chunk = Minu32(BLOB_CHUNK, p->blobSize - p->blobSent);
                slot->flags = MSG_RELIABLE | MSG_BLOB_CHUNK;
                slot->size = (u16)chunk;
                SDL_memcpy(slot->data, p->blob + p->blobSent, chunk);
                p->blobSent += chunk;
                if (p->blobSent == p->blobSize) p->blobStarted = p->blobQueued = false; // the window holds the rest
            }
        }
        else
        {
            if (p->ringRead == p->ringWrite) return;
            u16 length;
            RingCopyOut(p, &length, 2u);
            if (length == BLOB_MARKER) { p->blobStarted = true; continue; }
            slot->flags = MSG_RELIABLE;
            slot->size = length;
            RingCopyOut(p, slot->data, length);
        }
        slot->id = p->nextSendId++;
        slot->used = true;
        slot->lastSent = 0u;
    }
}

//------------------------------------------------------------------------
// sending

static void BeginData(Peer* p, Writer* w)
{
    Begin(w, Packet_Data);
    Write64(w, p->token);
    Write16(w, p->sendSeq);
    Write16(w, p->recvSeq);
    Write32(w, p->hasRecv ? p->recvBits : 0u);
}

static void EndData(Net* net, Peer* p, Writer* w, const u16* ids, u32 numIds, u64 now)
{
    SentPacket* sent = &p->history[p->sendSeq % HISTORY];
    // one that falls out of the history without an ack was lost
    if (sent->used) p->loss += ((sent->acked ? 0.0f : 1.0f) - p->loss) * 0.05f;
    sent->used = true;
    sent->acked = false;
    sent->seq = p->sendSeq;
    sent->time = now;
    sent->numIds = (u16)numIds;
    SDL_memcpy(sent->ids, ids, numIds * sizeof(u16));
    p->sendSeq++;
    p->lastSend = now;
    p->unacked = 0u;
    p->budget -= (f32)w->size;
    p->bytesOut += w->size;
    Transmit(net, p->addr, w);
}

static void FlushPeer(Net* net, Peer* p, u64 now)
{
    p->budget = Minf32(p->budget + (f32)(now - p->budgetTime) * ((f32)SEND_BYTES_PER_SEC * 0.001f), (f32)SEND_BURST);
    p->budgetTime = now;
    FillWindow(p);

    u64 resend = (u64)Maxf32(p->rtt * 1.5f + 30.0f, 80.0f);
    u32 unreliableAt = 0u;
    u16 cursor = p->oldestId;
    for (u32 packets = 0u; packets < PACKETS_PER_FLUSH && p->budget > 0.0f; packets++)
    {
        Writer w;
        BeginData(p, &w);
        u16 ids[IDS_PER_PACKET];
        u32 numIds = 0u;

        while (unreliableAt < p->unreliableSize)
        {
            u16 length;
            SDL_memcpy(&length, p->unreliable + unreliableAt, 2u);
            if (w.size + 3u + length > NET_MAX_PACKET) break;
            Write8(&w, 0u);
            Write16(&w, length);
            Write(&w, p->unreliable + unreliableAt + 2u, length);
            unreliableAt += 2u + length;
        }
        for (; cursor != p->nextSendId && numIds < IDS_PER_PACKET; cursor++)
        {
            Slot* slot = &p->window[cursor % WINDOW];
            if (!slot->used || (slot->lastSent && now - slot->lastSent < resend)) continue;
            if (w.size + 5u + slot->size > NET_MAX_PACKET) break;
            Write8(&w, slot->flags);
            Write16(&w, slot->size);
            Write16(&w, slot->id);
            Write(&w, slot->data, slot->size);
            slot->lastSent = now;
            ids[numIds++] = slot->id;
        }
        bool empty = w.size == DATA_HEADER_BYTES;
        bool ackDue = p->unacked > 0u && packets == 0u;
        if (empty && !ackDue && !(packets == 0u && now - p->lastSend >= KEEPALIVE_MS)) break;
        EndData(net, p, &w, ids, numIds, now);
        if (empty) break;
    }
    p->unreliableSize = 0u;
}

static void SendConnecting(Net* net, Peer* p, u64 now)
{
    if (p->lastResend && now - p->lastResend < CONNECT_RESEND_MS) return;
    p->lastResend = now;
    Writer w;
    if (p->state == Peer_Connecting)
    {
        Begin(&w, Packet_Connect);
        Write64(&w, p->clientSalt);
        while (w.size < CONNECT_BYTES) Write8(&w, 0u);
    }
    else
    {
        Begin(&w, Packet_Response);
        Write64(&w, p->token);
        Write(&w, p->name, NET_NAME_LENGTH);
        while (w.size < CONNECT_BYTES) Write8(&w, 0u);
    }
    Transmit(net, p->addr, &w);
}

void Net_Flush(Net* net, u64 nowMs)
{
    for (u32 i = 0; i < net->maxPeers; i++)
    {
        Peer* p = &net->peers[i];
        if (p->state == Peer_Connected) FlushPeer(net, p, nowMs);
        else if (p->state != Peer_Free) SendConnecting(net, p, nowMs);
    }
}

//------------------------------------------------------------------------
// receiving

static s32 FindPeer(const Net* net, NetAddr from)
{
    for (u32 i = 0; i < net->maxPeers; i++)
        if (net->peers[i].state != Peer_Free && SameAddr(net->peers[i].addr, from)) return (s32)i;
    return -1;
}

// magic: of the one asking, another version has to understand the answer
static void Deny(Net* net, NetAddr to, u32 magic, u64 clientSalt, NetReason reason)
{
    Writer w;
    Begin(&w, Packet_Deny);
    SDL_memcpy(w.data, &magic, 4u);
    Write64(&w, clientSalt);
    Write8(&w, (u8)reason);
    Transmit(net, to, &w);
}

static void Accept(Net* net, const Peer* p, u32 index)
{
    Writer w;
    Begin(&w, Packet_Accept);
    Write64(&w, p->token);
    Write8(&w, (u8)index);
    Transmit(net, p->addr, &w);
}

static bool AllowConnect(Net* net, u64 now)
{
    if (now - net->connectWindow >= 1000u) { net->connectWindow = now; net->connectCount = 0u; }
    return net->connectCount++ < CONNECTS_PER_SECOND;
}

void Net_SetName(Net* net, const char* name)
{
    SDL_strlcpy(net->name, name, sizeof(net->name));
}

void Net_Discover(const NetTransport* transport, NetAddr to)
{
    Writer w;
    Begin(&w, Packet_Discover);
    while (w.size < CONNECT_BYTES) Write8(&w, 0u); // larger than the answer
    transport->send(transport->handle, to, w.data, w.size);
}

bool Net_PollDiscovery(const NetTransport* transport, NetFound* out)
{
    u8 packet[NET_MAX_PACKET + 1u];
    NetAddr from;
    for (u32 i = 0; i < 64u; i++)
    {
        s32 size = transport->recv(transport->handle, &from, packet, sizeof(packet));
        if (size <= 0) return false;
        Reader r = { .data = packet, .size = (u32)size };
        u32 magic = Read32(&r);
        u8 type = Read8(&r);
        const char* name = (const char*)Take(&r, NET_NAME_LENGTH);
        u8 players = Read8(&r), maxPlayers = Read8(&r);
        if (r.failed || magic != NET_MAGIC || type != Packet_Info) continue;
        SDL_memset(out, 0, sizeof(*out));
        out->addr = from;
        out->players = players;
        out->maxPlayers = maxPlayers;
        u32 length = 0u;
        for (u32 c = 0; c < NET_NAME_LENGTH - 1u && name[c]; c++)
            if (name[c] >= 32 && name[c] < 127 && name[c] != '%') out->name[length++] = name[c];
        return true;
    }
    return false;
}

// server: a search on the local network, one player is the server's own
static void OnDiscover(Net* net, NetAddr from, u32 size, u64 now)
{
    if (size < CONNECT_BYTES || !AllowConnect(net, now)) return;
    u32 players = 1u;
    for (u32 i = 0; i < net->maxPeers; i++) players += net->peers[i].state == Peer_Connected ? 1u : 0u;
    Writer w;
    Begin(&w, Packet_Info);
    Write(&w, net->name, NET_NAME_LENGTH);
    Write8(&w, (u8)players);
    Write8(&w, (u8)(net->maxPeers + 1u));
    Transmit(net, from, &w);
}

static void OnConnect(Net* net, NetAddr from, Reader* r, u32 size, u64 now)
{
    u64 clientSalt = Read64(r);
    if (r->failed || size < CONNECT_BYTES || !AllowConnect(net, now)) return;

    Pending* slot = NULL;
    for (u32 i = 0; i < PENDING_MAX; i++)
    {
        Pending* pending = &net->pending[i];
        if (pending->used && SameAddr(pending->addr, from) && pending->clientSalt == clientSalt) { slot = pending; break; }
        if (!slot || !pending->used || pending->time < slot->time) slot = pending; // the oldest gives way
    }
    if (!slot->used || !SameAddr(slot->addr, from) || slot->clientSalt != clientSalt)
        *slot = (Pending){ .addr = from, .clientSalt = clientSalt, .hostSalt = Salt(), .used = true };
    slot->time = now;

    Writer w;
    Begin(&w, Packet_Challenge);
    Write64(&w, clientSalt);
    Write64(&w, slot->hostSalt);
    Transmit(net, from, &w);
}

static void OnResponse(Net* net, NetAddr from, Reader* r, u64 now, NetEventFn onEvent, void* user)
{
    u64 token = Read64(r);
    const void* name = Take(r, NET_NAME_LENGTH);
    if (r->failed) return;

    s32 known = FindPeer(net, from);
    if (known >= 0 && net->peers[known].token == token) { Accept(net, &net->peers[known], (u32)known); return; } // the accept got lost

    Pending* pending = NULL;
    for (u32 i = 0; i < PENDING_MAX && !pending; i++)
        if (net->pending[i].used && SameAddr(net->pending[i].addr, from) && (net->pending[i].clientSalt ^ net->pending[i].hostSalt) == token)
            pending = &net->pending[i];
    if (!pending) return;

    if (known >= 0) Drop(net, (u32)known, NetReason_Timeout, onEvent, user); // the same machine came back
    u32 index = 0u;
    while (index < net->maxPeers && net->peers[index].state != Peer_Free) index++;
    if (index == net->maxPeers) { Deny(net, from, NET_MAGIC, pending->clientSalt, NetReason_Full); return; }

    Peer* p = &net->peers[index];
    StartPeer(p, from, now);
    p->state = Peer_Connected;
    p->token = token;
    p->clientSalt = pending->clientSalt;
    pending->used = false;
    // printable ascii only, it is shown on screen and keys the saved player
    const char* text = (const char*)name;
    u32 length = 0u;
    for (u32 i = 0; i < NET_NAME_LENGTH - 1u && text[i]; i++)
        if (text[i] >= 32 && text[i] < 127 && text[i] != '%') p->name[length++] = text[i];
    if (!length) SDL_strlcpy(p->name, "Player", sizeof(p->name));
    Accept(net, p, index);
    Emit(onEvent, user, (NetEvent){ .type = NetEvent_Connected, .peer = index, .name = p->name });
}

static void Acked(Peer* p, u16 seq, u64 now)
{
    SentPacket* sent = &p->history[seq % HISTORY];
    if (!sent->used || sent->seq != seq || sent->acked) return;
    sent->acked = true;
    p->rtt += ((f32)(now - sent->time) - p->rtt) * 0.1f;
    for (u32 i = 0; i < sent->numIds; i++)
    {
        Slot* slot = &p->window[sent->ids[i] % WINDOW];
        if (slot->used && slot->id == sent->ids[i]) slot->used = false;
    }
    while (p->oldestId != p->nextSendId && !p->window[p->oldestId % WINDOW].used) p->oldestId++;
}

// one reliable message in order. false: the peer sent something that cannot be right
static bool Deliver(Net* net, u32 index, u8 flags, const u8* data, u32 size, NetEventFn onEvent, void* user)
{
    Peer* p = &net->peers[index];
    if (flags & MSG_BLOB_BEGIN)
    {
        u32 total = 0u;
        if (size != 4u) return false;
        SDL_memcpy(&total, data, 4u);
        if (!net->blobBuffer || total == 0u || total > net->blobCapacity) return false;
        p->blobArriving = true;
        p->blobExpected = total;
        p->blobReceived = 0u;
    }
    else if (flags & MSG_BLOB_CHUNK)
    {
        if (!p->blobArriving || size > p->blobExpected - p->blobReceived) return false;
        SDL_memcpy(net->blobBuffer + p->blobReceived, data, size);
        p->blobReceived += size;
        if (p->blobReceived != p->blobExpected) return true;
        p->blobArriving = false;
        Emit(onEvent, user, (NetEvent){ .type = NetEvent_Blob, .peer = index, .data = net->blobBuffer, .size = p->blobReceived });
    }
    else Emit(onEvent, user, (NetEvent){ .type = NetEvent_Message, .peer = index, .data = data, .size = size });
    return true;
}

static void OnData(Net* net, u32 index, Reader* r, u64 now, NetEventFn onEvent, void* user)
{
    Peer* p = &net->peers[index];
    u16 seq = Read16(r);
    u16 ack = Read16(r);
    u32 ackBits = Read32(r);
    if (r->failed) return;

    bool stale = false;
    if (!p->hasRecv || SeqNewer(seq, p->recvSeq))
    {
        u32 shift = p->hasRecv ? (u16)(seq - p->recvSeq) : 32u;
        u32 bits = shift < 32u ? p->recvBits << shift : 0u;
        if (p->hasRecv && shift <= 32u) bits |= 1u << (shift - 1u);
        p->recvBits = bits;
        p->recvSeq = seq;
        p->hasRecv = true;
    }
    else
    {
        u32 behind = (u16)(p->recvSeq - seq);
        if (behind == 0u || behind > 32u || (p->recvBits & (1u << (behind - 1u)))) return; // seen or too old
        p->recvBits |= 1u << (behind - 1u);
        stale = true;
    }
    p->lastRecv = now;
    p->unacked++;

    Acked(p, ack, now);
    for (u32 i = 0; i < 32u; i++)
        if (ackBits & (1u << i)) Acked(p, (u16)(ack - 1u - i), now);

    while (r->pos < r->size)
    {
        u8 flags = Read8(r);
        u16 size = Read16(r);
        u16 id = (flags & MSG_RELIABLE) ? Read16(r) : 0u;
        const u8* data = Take(r, size);
        if (r->failed || size == 0u || size > NET_MAX_MESSAGE) return;
        if (!(flags & MSG_RELIABLE))
        {
            if (!stale) Emit(onEvent, user, (NetEvent){ .type = NetEvent_Message, .peer = index, .data = data, .size = size });
        }
        else if ((u16)(id - p->nextRecvId) < WINDOW)
        {
            Slot* slot = &p->inbox[id % WINDOW];
            if (slot->used) continue;
            slot->used = true;
            slot->id = id;
            slot->size = size;
            slot->flags = flags;
            SDL_memcpy(slot->data, data, size);
        }
        if (p->state != Peer_Connected) return; // the handler disconnected
    }

    Slot* slot = &p->inbox[p->nextRecvId % WINDOW];
    while (p->state == Peer_Connected && slot->used && slot->id == p->nextRecvId)
    {
        slot->used = false;
        p->nextRecvId++;
        if (!Deliver(net, index, slot->flags, slot->data, slot->size, onEvent, user))
        {
            AX_WARN("peer %u sent a broken blob", index);
            SendDisconnect(net, p, NetReason_Error);
            Drop(net, index, NetReason_Error, onEvent, user);
            return;
        }
        slot = &p->inbox[p->nextRecvId % WINDOW];
    }
}

static void OnPacket(Net* net, NetAddr from, const u8* data, u32 size, u64 now, NetEventFn onEvent, void* user)
{
    Reader r = { .data = data, .size = size };
    u32 magic = Read32(&r);
    u8 type = Read8(&r);
    if (r.failed || type >= Packet_Count) return;
    if (magic != NET_MAGIC)
    {
        // an older or newer game asking to join hears why it cannot
        if (net->server && type == Packet_Connect && size >= CONNECT_BYTES && AllowConnect(net, now))
            Deny(net, from, magic, Read64(&r), NetReason_Version);
        return;
    }
    if (net->server && type == Packet_Connect) { OnConnect(net, from, &r, size, now); return; }
    if (net->server && type == Packet_Response) { OnResponse(net, from, &r, now, onEvent, user); return; }
    if (net->server && type == Packet_Discover) { OnDiscover(net, from, size, now); return; }

    s32 index = FindPeer(net, from);
    if (index < 0) return;
    Peer* p = &net->peers[index];
    if (now - p->recvWindow >= 1000u) { p->recvWindow = now; p->recvCount = 0u; }
    if (p->recvCount++ >= RECV_PER_SECOND) return;
    p->bytesIn += size;

    u64 token = Read64(&r);
    if (r.failed) return;
    if (!net->server && type == Packet_Challenge && p->state == Peer_Connecting)
    {
        u64 hostSalt = Read64(&r);
        if (r.failed || token != p->clientSalt) return;
        p->token = p->clientSalt ^ hostSalt;
        p->state = Peer_Responding;
        p->lastResend = 0u;
        p->lastRecv = now;
    }
    else if (!net->server && type == Packet_Deny && p->state != Peer_Connected)
    {
        u8 reason = Read8(&r);
        if (r.failed || token != p->clientSalt) return;
        Drop(net, (u32)index, reason < NetReason_Count ? reason : NetReason_Error, onEvent, user);
    }
    else if (!net->server && type == Packet_Accept && p->state == Peer_Responding && token == p->token)
    {
        p->state = Peer_Connected;
        p->lastRecv = now;
        Emit(onEvent, user, (NetEvent){ .type = NetEvent_Connected, .peer = 0u, .name = p->name });
    }
    else if (type == Packet_Data && p->state == Peer_Connected && token == p->token) OnData(net, (u32)index, &r, now, onEvent, user);
    else if (type == Packet_Disconnect && p->state == Peer_Connected && token == p->token)
    {
        u8 reason = Read8(&r);
        Drop(net, (u32)index, !r.failed && reason < NetReason_Count ? reason : NetReason_Quit, onEvent, user);
    }
}

void Net_Update(Net* net, u64 nowMs, NetEventFn onEvent, void* user)
{
    u8 packet[NET_MAX_PACKET + 1u];
    NetAddr from;
    // bounded, a flood cannot hold the frame
    for (u32 i = 0; i < 1024u; i++)
    {
        s32 size = net->transport.recv(net->transport.handle, &from, packet, sizeof(packet));
        if (size <= 0) break;
        if ((u32)size > NET_MAX_PACKET) continue;
        OnPacket(net, from, packet, (u32)size, nowMs, onEvent, user);
        s32 index = FindPeer(net, from);
        // acks must keep up with a bulk transfer, their window is 32 packets
        if (index >= 0 && net->peers[index].state == Peer_Connected && net->peers[index].unacked >= 16u)
            FlushPeer(net, &net->peers[index], nowMs);
    }

    for (u32 i = 0; i < net->maxPeers; i++)
    {
        Peer* p = &net->peers[i];
        if (p->state == Peer_Free) continue;
        u64 limit = p->state == Peer_Connected ? NET_TIMEOUT_MS : CONNECT_TIMEOUT_MS;
        u64 since = p->state == Peer_Connected ? p->lastRecv : p->startTime;
        if (p->failed) { Drop(net, i, NetReason_Error, onEvent, user); continue; }
        if (nowMs > since && nowMs - since > limit) { Drop(net, i, NetReason_Timeout, onEvent, user); continue; }
        if (nowMs - p->statTime >= 1000u)
        {
            p->rateIn = (u32)((u64)p->bytesIn * 1000u / (nowMs - p->statTime));
            p->rateOut = (u32)((u64)p->bytesOut * 1000u / (nowMs - p->statTime));
            p->bytesIn = p->bytesOut = 0u;
            p->statTime = nowMs;
        }
    }
}
