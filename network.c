#include "network.h"
#include "types.h"

#include <stdio.h>
#include <string.h>

#include <emscripten.h>
#include <emscripten/websocket.h>

static EMSCRIPTEN_WEBSOCKET_T socket_handle = 0;
static bool connected = false;
static int local_player_id = -1;

static RemotePlayerState remote_players[MAX_REMOTE_PLAYERS];


//network condition simulation
//queue and random numbers

//incoming PLAYER packets are not applied right away
//each one is stamped with a delivery time  (now + latency + 
//jitter) and held in this queue until that time arrives
// Packet loss simply means a packet is never added to the queue

typedef struct
{
    bool used;
    int player_id;
    float x;
    float y;
    float angle;
    
    double deliver_time; 
    // emscripten_get_now() timestamp in ms

} PendingPacket;

static PendingPacket pending_packets[NETSIM_QUEUE_SIZE];
//used to keep packets in order
static double last_deliver_time = 0.0; 
static unsigned int netsim_rng = NETSIM_RANDOM_SEED;

//small xorshift PRNG so the simulator doesnt disturb rand() elsewhere
static unsigned int NetSim_Random(void)
{
    if (netsim_rng == 0)
    {
        netsim_rng = 1; //xorshift must never be 0
    }
    netsim_rng ^= netsim_rng << 13;
    netsim_rng ^= netsim_rng >> 17;
    netsim_rng ^= netsim_rng << 5;
    return netsim_rng;
}

//empties the queue (on connect / disconnect)
static void NetSim_Clear(void)
{
    for (int i = 0; i < NETSIM_QUEUE_SIZE; i++)
    {
        pending_packets[i].used = false;
    }
    last_deliver_time = 0.0;
    netsim_rng = NETSIM_RANDOM_SEED;
}

//removes queued packets from one player (used when they leave)
static void NetSim_PurgePlayer(int player_id)
{
    for (int i = 0; i < NETSIM_QUEUE_SIZE; i++)
    {
        if (pending_packets[i].used &&
            pending_packets[i].player_id == player_id)
        {
            pending_packets[i].used = false;
        }
    }
}

static void ClearRemotePlayers(void)
{
    for (int i = 0; i < MAX_REMOTE_PLAYERS; i++)
    {
        remote_players[i].player_id = -1;
        remote_players[i].x = 0.0f;
        remote_players[i].y = 0.0f;
        remote_players[i].angle = 0.0f;
        remote_players[i].active = false;
        remote_players[i].update_id = 0;
    }
    NetSim_Clear();
}

static int FindPlayerSlot(int player_id)
{
    for (int i = 0; i < MAX_REMOTE_PLAYERS; i++)
    {
        if (remote_players[i].active &&
            remote_players[i].player_id == player_id)
        {
            return i;
        }
    }
    return -1;
}

static int FindFreeSlot(void)
{
    for (int i = 0; i < MAX_REMOTE_PLAYERS; i++)
    {
        if (!remote_players[i].active)
        {
            return i;
        }
    }
    return -1;
}


//applies a PLAYER update to remote_players[]
static void ApplyPlayerUpdate(int sender_id, float x, float y, float angle)
{
    int slot = FindPlayerSlot(sender_id); 
    if (slot < 0)
    {
        slot = FindFreeSlot();
    }
    if (slot >= 0)
    {
        remote_players[slot].player_id = sender_id;
        remote_players[slot].x = x;
        remote_players[slot].y = y; 
        remote_players[slot].angle = angle;

        //new packet arrived (even if position is unchanged)
        remote_players[slot].update_id++;
        remote_players[slot].active = true; 
    }
}

//sends a log line to the multiplayer server so it prints in the
//server terminal. LOG messages are never delayed or dropped by the simulator
static void NetSim_ServerLog(const char *text)
{
    if (!connected || socket_handle <= 0)
    {
        return;
    }

    char message[160];
    snprintf(message, sizeof(message), "LOG|%s", text);
    emscripten_websocket_send_utf8_text(socket_handle, message);
}


 //entry point for every received PLAYER packet
 //decides whether the packet is lost
 //and when it will be delivered
static void NetSim_ReceivePlayerPacket(int sender_id, float x, float y, float angle)
{
#if !NETSIM_ENABLED
    ApplyPlayerUpdate(sender_id, x, y, angle);
    return;
#else
    //packet loss, roll 0-99, drop if below the loss percentage
    if ((int)(NetSim_Random() % 100) < NETSIM_PACKET_LOSS_PERCENT)
    {
#if NETSIM_LOG
        {
            char log_text[120];
            snprintf(log_text, sizeof(log_text),
                     "DROPPED packet from player %d", sender_id);
            NetSim_ServerLog(log_text);
        }
#endif
        return;
    }

    //latency + jitter 
    //jitter is uniform in [-JITTER, +JITTER]
    double jitter = 0.0;
    if (NETSIM_JITTER_MS > 0)
    {
        jitter = (double)(NetSim_Random() % (2 * NETSIM_JITTER_MS + 1))
                 - (double)NETSIM_JITTER_MS;
    }

    double delay = (double)NETSIM_LATENCY_MS + jitter;
    if (delay < 0.0)
    {
        delay = 0.0;
    }

    double deliver_time = emscripten_get_now() + delay;

    //optionally forbid reordering
    //a packet can never arrive before one that was received earlier
#if !NETSIM_ALLOW_REORDER
    if (deliver_time < last_deliver_time)
    {
        deliver_time = last_deliver_time;
    }
    last_deliver_time = deliver_time;
#endif

    //store in the first free queue slot (drop if queue is full)
    for (int i = 0; i < NETSIM_QUEUE_SIZE; i++)
    {
        if (!pending_packets[i].used)
        {
            pending_packets[i].used = true;
            pending_packets[i].player_id = sender_id;
            pending_packets[i].x = x;
            pending_packets[i].y = y;
            pending_packets[i].angle = angle;
            pending_packets[i].deliver_time = deliver_time;
#if NETSIM_LOG
            {
                char log_text[120];
                snprintf(log_text, sizeof(log_text),
                         "player %d delayed %.0f ms", sender_id, delay);
                NetSim_ServerLog(log_text);
            }
#endif
            return;
        }
    }
#endif
}


//called every frame
//delivers queued packets whose time has come earliest first 
//so reordering only happens if allowed above
static void NetSim_DeliverDuePackets(void)
{
#if NETSIM_ENABLED
    double now = emscripten_get_now();
    while (1)
    {
        int best = -1;
        for (int i = 0; i < NETSIM_QUEUE_SIZE; i++)
        {
            if (pending_packets[i].used &&
                (best < 0 ||
                 pending_packets[i].deliver_time < pending_packets[best].deliver_time))
            {
                best = i;
            }
        }
        if (best < 0 || pending_packets[best].deliver_time > now)
        {
            break; //nothing left that is due yet
        }

        ApplyPlayerUpdate(
            pending_packets[best].player_id,
            pending_packets[best].x,
            pending_packets[best].y,
            pending_packets[best].angle);
        pending_packets[best].used = false;
    }
#endif
}


static EM_BOOL OnOpen(
    int event_type,
    const EmscriptenWebSocketOpenEvent *event,
    void *user_data)
{
    connected = true;
    printf("[Network] Connected to server.\n");
    return EM_TRUE;
}

static EM_BOOL OnMessage(
    int event_type,
    const EmscriptenWebSocketMessageEvent *event,
    void *user_data)
{
    if (!event->isText)
    {
        return EM_TRUE;
    }

    char message[256];

    size_t copy_length = event->numBytes;

    if (copy_length >= sizeof(message))
    {
        copy_length = sizeof(message) - 1;
    }

    memcpy(
        message,
        event->data,
        copy_length);

    message[copy_length] = '\0';

    if (strncmp(message, "WELCOME|", 8) == 0)
    {
        int received_id;

        if (
            sscanf(
                message,
                "WELCOME|%d",
                &received_id) == 1)
        {
            local_player_id = received_id;

            printf(
                "[Network] Assigned Player ID: %d\n",
                local_player_id);
        }

        return EM_TRUE;
    }

    if (strncmp(message, "PLAYER|", 7) == 0)
    {
        int sender_id;

        float x;
        float y;
        float angle;

        int values_read = sscanf(
            message,
            "PLAYER|%d|%f|%f|%f",
            &sender_id,
            &x,
            &y,
            &angle);

        if (values_read == 4)
        {
             NetSim_ReceivePlayerPacket(sender_id, x, y, angle); 
        }
        else
        {
            printf(
                "[Network] Invalid PLAYER message: %s\n",
                message);
        }

        return EM_TRUE;
    }

    if (strncmp(message, "LEAVE|", 6) == 0)
    {
        int left_id;

        if (sscanf(message, "LEAVE|%d", &left_id) == 1)
        {
            NetSim_PurgePlayer(left_id);
            int slot = FindPlayerSlot(left_id);

            if (slot >= 0)
            {
                remote_players[slot].active = false;
                remote_players[slot].player_id = -1;
                remote_players[slot].update_id = 0;
            }
        }

        return EM_TRUE;
    }

    printf(
        "[Network] Unknown message: %s\n",
        message);

    return EM_TRUE;
}

static EM_BOOL OnError(
    int event_type,
    const EmscriptenWebSocketErrorEvent *event,
    void *user_data)
{
    printf("[Network] WebSocket error.\n");
    return EM_TRUE;
}

static EM_BOOL OnClose(
    int event_type,
    const EmscriptenWebSocketCloseEvent *event,
    void *user_data)
{
    connected = false;
    local_player_id = -1;

    ClearRemotePlayers();

    printf(
        "[Network] Connection closed. Code: %d\n",
        event->code);

    if (socket_handle > 0)
    {
        emscripten_websocket_delete(
            socket_handle);

        socket_handle = 0;
    }

    return EM_TRUE;
}

void Network_Init(
    const char *server_url)
{
    connected = false;
    local_player_id = -1;

    ClearRemotePlayers();

    if (!emscripten_websocket_is_supported())
    {
        printf(
            "[Network] WebSockets are not supported.\n");

        return;
    }

    EmscriptenWebSocketCreateAttributes attributes;

    emscripten_websocket_init_create_attributes(
        &attributes);

    attributes.url = server_url;
    attributes.protocols = NULL;
    attributes.createOnMainThread = EM_TRUE;

    socket_handle =
        emscripten_websocket_new(
            &attributes);

    if (socket_handle <= 0)
    {
        printf(
            "[Network] Failed to create WebSocket.\n");

        socket_handle = 0;
        return;
    }

    emscripten_websocket_set_onopen_callback(
        socket_handle,
        NULL,
        OnOpen);

    emscripten_websocket_set_onmessage_callback(
        socket_handle,
        NULL,
        OnMessage);

    emscripten_websocket_set_onerror_callback(
        socket_handle,
        NULL,
        OnError);

    emscripten_websocket_set_onclose_callback(
        socket_handle,
        NULL,
        OnClose);

    printf(
        "[Network] Attempting connection to %s...\n",
        server_url);
}

void Network_SendPlayerState(
    float x,
    float y,
    float angle)
{
    if (
        !connected ||
        socket_handle <= 0)
    {
        return;
    }

    char message[128];

    snprintf(
        message,
        sizeof(message),
        "STATE|%.2f|%.2f|%.4f",
        x,
        y,
        angle);

    EMSCRIPTEN_RESULT result =
        emscripten_websocket_send_utf8_text(
            socket_handle,
            message);

    if (result != EMSCRIPTEN_RESULT_SUCCESS)
    {
        printf(
            "[Network] Failed to send player state.\n");
    }
}

bool Network_IsConnected(void)
{
    return connected;
}

int Network_GetLocalPlayerId(void)
{
    return local_player_id;
}

int Network_GetRemotePlayers(
    RemotePlayerState *out_states,
    int max_states)
{
    if (out_states == NULL)
    {
        return 0;
    }

    NetSim_DeliverDuePackets();

    int count = 0;

    for (int i = 0; i < MAX_REMOTE_PLAYERS && count < max_states; i++)
    {
        if (remote_players[i].active)
        {
            out_states[count++] = remote_players[i];
        }
    }

    return count;
}

void Network_Shutdown(void)
{
    if (socket_handle > 0)
    {
        emscripten_websocket_close(
            socket_handle,
            1000,
            "Client shutting down");
    }
}
