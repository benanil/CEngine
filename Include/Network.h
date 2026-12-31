#ifndef NETWORK_H
#define NETWORK_H

#include "Include/Common.h"

// thin connection layer over datagrams: handshake, unreliable and reliable ordered messages, one large blob at a
// time, rate limits and stats. Source/Network/Net.c knows no sockets (NetTransport), no clock (the caller passes
// milliseconds) and no game. NetSocket.c is the UDP transport of the desktop and android, web has none.
// every received byte is untrusted: sizes are checked before they are read, unknown peers are ignored

#define NET_PROTOCOL_VERSION 15u
#define NET_DEFAULT_PORT     27960u
#define NET_MAX_PEERS        4u
#define NET_MAX_PACKET       1200u
#define NET_MAX_MESSAGE      1024u
#define NET_MAX_BLOB         (64u * 1024u * 1024u)
#define NET_NAME_LENGTH      24u
#define NET_TIMEOUT_MS       10000u

typedef struct NetAddr_
{
    u32 ip;   // host order, 127.0.0.1 is 0x7F000001
    u16 port;
    u16 pad;
} NetAddr;

// where datagrams go. the functions live in the engine, a gameplay reload does not move them
typedef struct NetTransport_
{
    bool (*send)(u64 handle, NetAddr to, const void* data, u32 size);
    s32  (*recv)(u64 handle, NetAddr* from, void* data, u32 capacity); // bytes, 0: nothing waits
    void (*close)(u64 handle);
    u64  handle;
} NetTransport;

typedef enum NetChannel_
{
    NetChannel_Unreliable,
    NetChannel_Reliable
} NetChannel;

typedef enum NetReason_
{
    NetReason_Quit,
    NetReason_Timeout,
    NetReason_Full,
    NetReason_Version,
    NetReason_Error, // broken or hostile data
    NetReason_Count
} NetReason;

typedef enum NetEventType_
{
    NetEvent_Connected,    // peer, name
    NetEvent_Disconnected, // peer, reason. also a connect that failed
    NetEvent_Message,      // peer, data, size
    NetEvent_Blob          // peer, data (the blob buffer), size
} NetEventType;

typedef struct NetEvent_
{
    u32         type, peer, reason, size;
    const u8*   data; // valid inside the callback only
    const char* name;
} NetEvent;

typedef void (*NetEventFn)(void* user, const NetEvent* event);

typedef struct NetStats_
{
    f32 pingMs;
    f32 loss;                  // 0..1 of the packets sent lately
    u32 bytesInPerSecond;
    u32 bytesOutPerSecond;
} NetStats;

typedef struct Net_ Net;

// the caller owns the memory (16 byte aligned, Net_MemorySize bytes). a server takes over the transport and waits,
// a client calls Net_Connect, the server is its peer 0
u64  Net_MemorySize(void);
Net* Net_Create(void* memory, NetTransport transport, bool server, u32 maxPeers);
// disconnects everyone and closes the transport
void Net_Destroy(Net* net, u64 nowMs);

// where a received blob is put together, without one a blob disconnects the sender
void Net_SetBlobBuffer(Net* net, void* buffer, u32 capacity);

bool Net_Connect(Net* net, NetAddr server, const char* name, u64 nowMs);
// receives, times out, delivers events
void Net_Update(Net* net, u64 nowMs, NetEventFn onEvent, void* user);
// sends what is queued, call once a frame after the messages of the frame
void Net_Flush(Net* net, u64 nowMs);

// false when the peer is gone or its queue is full. a full reliable queue disconnects the peer
bool Net_Send(Net* net, u32 peer, NetChannel channel, const void* data, u32 size);
// data has to stay as it is until Net_BlobPending is false. ordered with the reliable messages around it
bool Net_SendBlob(Net* net, u32 peer, const void* data, u32 size);
bool Net_BlobPending(const Net* net, u32 peer);
// how much of the blob that is arriving has arrived, false when none is
bool Net_BlobProgress(const Net* net, u32* received, u32* total);

void Net_Disconnect(Net* net, u32 peer, NetReason reason, u64 nowMs);
bool Net_Connected(const Net* net, u32 peer);
bool Net_Connecting(const Net* net);
const char* Net_PeerName(const Net* net, u32 peer);
NetStats Net_GetStats(const Net* net, u32 peer);
const char* Net_ReasonText(u32 reason);

// the name a server answers a search with
void Net_SetName(Net* net, const char* name);

//------------------------------------------------------------------------
// finding servers on the local network: broadcast to the port, servers answer. no connection is made

typedef struct NetFound_
{
    NetAddr addr;
    char    name[NET_NAME_LENGTH];
    u8      players, maxPlayers;
} NetFound;

void Net_Discover(const NetTransport* transport, NetAddr to);
// one answer per call, false when nothing waits
bool Net_PollDiscovery(const NetTransport* transport, NetFound* out);

//------------------------------------------------------------------------
// rooms on a relay server (Server/relay.py): players type a room name, no address, no router setup. the relay transport
// wraps a socket. host and player then try to reach each other directly (UDP hole punching) and use the relay only
// while that does not work. direct packets still pass, so a host on a relay is also found on the local network

#define NET_RELAY_PORT  27961u
#define NET_ROOM_LENGTH 24u // bytes of a room name, with the terminating zero

typedef struct NetRelay_ NetRelay;

typedef enum NetRelayState_
{
    NetRelay_Connecting, // no answer yet
    NetRelay_Ready,      // hosting: the room is open. joining: in the game
    NetRelay_NoGame,     // no room has this name
    NetRelay_Full,
    NetRelay_Busy,       // the relay takes no more games
    NetRelay_Taken,      // hosting: another game has this name
    NetRelay_Password,   // joining: the room is locked, no or a wrong password
    NetRelay_OldServer   // hosting with a password: the relay does not know passwords, anybody could join
} NetRelayState;

u64  NetRelay_MemorySize(void);
// takes over the socket. room: the name to open or join, a host with NULL or "" gets a random one from the relay.
// password NULL or "": anybody may join. else the relay gets a hash of it, never the text, and a host takes players
// through the relay only: no search and no direct address on the local network, they would pass the password by.
// memory has to live until the transport is closed
NetTransport NetRelay_Wrap(void* memory, NetTransport udp, NetAddr relay, bool host, const char* room, const char* password);
u32  NetRelay_State(const NetRelay* relay);
const char* NetRelay_Room(const NetRelay* relay); // hosting: "" until the relay opened it
// what a joining player connects to, the relay forwards it to the host
NetAddr NetRelay_HostAddress(void);
// how many connections go past the relay right now
u32  NetRelay_DirectPeers(const NetRelay* relay);
// "  my  island" to "MY ISLAND", false when it is shorter than 3 or does not fit
bool NetRelay_ParseRoom(const char* text, char out[NET_ROOM_LENGTH]);

//------------------------------------------------------------------------
// the open rooms of a relay, for a list to pick from. no connection is made

#define NET_ROOMS_MAX 32u

typedef struct NetRoom_
{
    char name[NET_ROOM_LENGTH];
    u8   players, maxPlayers, locked, pad;
    u16  version; // NET_PROTOCOL_VERSION of the host, 0: unknown
} NetRoom;

typedef struct NetRoomQuery_ // zero it for a new relay
{
    u8   cookie[8];
    bool hasCookie;
} NetRoomQuery;

// call every few seconds, then poll the same socket every frame
void NetRelay_AskRooms(const NetTransport* transport, NetAddr relay, NetRoomQuery* query);
// true when a list arrived: rooms (NET_ROOMS_MAX of them), count of them and total on the relay
bool NetRelay_PollRooms(const NetTransport* transport, NetAddr relay, NetRoomQuery* query, NetRoom* rooms, u32* count, u32* total);

//------------------------------------------------------------------------
// NetSocket.c

// the address of this machine a datagram to target would leave from, nothing is sent
bool NetSocket_LocalAddress(NetAddr target, NetAddr* out);

// non blocking UDP socket, port 0 picks one. false on web
bool NetSocket_Open(NetTransport* out, u16 port);
// "a.b.c.d", "a.b.c.d:port" or "localhost"
bool NetAddr_Parse(const char* text, u16 defaultPort, NetAddr* out);

#endif // NETWORK_H
