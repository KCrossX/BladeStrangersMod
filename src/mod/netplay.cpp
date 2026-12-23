#include "netplay.h"

#include <windows.h>
#include <intrin.h>
#include <math.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "battle.h"
#include "determinism.h"
#include "gekkonet.h"
#include "hooks.h"
#include "log.h"
#include "pacing.h"
#include "rollback.h"
#include "savestate.h"
#include "version.h"

namespace mod {
namespace {

// ---- game data -------------------------------------------------------------------------------
// Player -> RInput, offline (the lookup at 0x195170, its non-online branch):
//   app = [0x5F0860]; [app+0x9E0] != 0 -> no input (demo/CPU);
//   settings = [app+0x9E4]; slot P1 = [settings+0x994C], P2 = [settings+0xE7F4];
//   RInput = [[0x5F36D8] + 4 + slot*4].
constexpr uint32_t kAppGlobal = 0x5F0860;
constexpr uint32_t kInputMgrGlobal = 0x5F36D8;
constexpr unsigned kQueueOffset = 0x1E8;  // RInput's device event queue (RInput::update pops it)
constexpr int kStateBytes = 0x34;

// ---- settings --------------------------------------------------------------------------------
int g_mode = 0;          // 0 off, 1 simulated opponent, 2 UDP (two game copies / direct IP)
bool g_gk = false;       // [netplay] engine=1: GekkoNet decides (mode 2 only), see "GekkoNet" below
int g_side = 1;          // [netplay] side: the player this copy controls (1 = P1, 2 = P2)
int g_localSource = 0;   // [netplay] local_input: 0 this PC's controller, 1 echo the remote player's input
int g_localPort = 7000;  // [netplay] port
char g_remoteHost[64] = "127.0.0.1";
int g_remotePort = 7001;  // [netplay] remote = host:port
unsigned g_fightId = 0;   // fights started in netplay; packets of other fights are dropped (UDP)
bool g_peerJoined = false;  // a packet of this fight came from the other game (it reached this fight too)
int g_delay = 2;         // input delay (frames)
int g_latencyMs = 60;    // simulated one-way latency
int g_jitterMs = 10;     // + random 0..jitter per packet
int g_lossPct = 2;       // packets dropped (%)
bool g_udpSim = false;   // [netplay] udp_sim: mode 2 also delays/drops arriving packets as above
int g_spikeMs = 0;       // [netplay] sim_spike_ms: extra latency during a spike (0 = no spikes)
int g_spikeEveryS = 10;  // [netplay] sim_spike_every_s: one spike this often
int g_spikeLenMs = 500;  // [netplay] sim_spike_length_ms: how long each spike lasts
bool g_spikeRandom = false;  // [netplay] sim_spike_random: irregular spikes (see SpikeExtra)
unsigned g_spikePackets = 0;  // packets that got the spike's extra latency
int g_remoteSource = 0;  // simulated opponent's input: 0 echo of P1, 1 P2's controller
int g_echoFrames = 30;   // echo: P2 repeats P1's input from this many frames ago
bool g_padCheck = true;  // [netplay] pad_check: log XInput vs received input
constexpr int kMaxAhead = 7;   // unconfirmed remote frames we may simulate (ring of 8 saves)
constexpr int kRingIn = 256;   // per-frame input history
constexpr int kMaxSend = 20;   // frames per input packet (redundancy against loss)

// One frame of one player's input: the whole 0x34-byte state RInput::update
// pops. Button bits at +0; the d-pad and sticks are floats (+0x0C, +0x10,
// +0x18, +0x1C are the four directions, filled from the pad at 0x3005D6..).
struct In {
    uint8_t s[kStateBytes];
};
bool Same(const In& a, const In& b) { return memcmp(a.s, b.s, kStateBytes) == 0; }

// Both machines must feed identical states, and stick noise must not count as
// a new input: the floats at +0x08..+0x1C are snapped to steps of 1/32, with
// |v| < 0.1 as 0.
In Canonical(const uint8_t* raw) {
    In in;
    memcpy(in.s, raw, kStateBytes);
    for (int o = 0x08; o <= 0x1C; o += 4) {
        float v;
        memcpy(&v, in.s + o, 4);
        if (!(v == v) || (v > -0.1f && v < 0.1f)) {
            v = 0;
        } else {
            if (v > 1.f) v = 1.f;
            if (v < -1.f) v = -1.f;
            v = (float)(int)(v * 32.f + (v > 0 ? 0.5f : -0.5f)) / 32.f;
        }
        memcpy(in.s + o, &v, 4);
    }
    return in;
}

uint32_t g_rng = 0x9E3779B9;
uint32_t Rand() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

LARGE_INTEGER g_freq;
double NowMs() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return 1000.0 * double(t.QuadPart) / double(g_freq.QuadPart);
}

// ---- simulated link --------------------------------------------------------------------------
// Two directions (0: us -> peer, 1: peer -> us). Each packet is delivered
// after latency + random jitter (so packets can arrive out of order), or lost.
constexpr int kLinkSlots = 512;
constexpr int kMaxPacket = 1400;  // our input packets: up to 16 + kMaxSend * (1 + kStateBytes); GekkoNet's: ~1050
struct LinkPacket {
    bool used;
    double at;
    int len;
    uint8_t data[kMaxPacket];
};
LinkPacket g_link[2][kLinkSlots];
unsigned g_sent = 0, g_lost = 0;

// Extra latency now, 0 outside spikes. Regular: sim_spike_ms for
// sim_spike_length_ms out of every sim_spike_every_s. Irregular: on average that
// often (half to one and a half times the interval), each spike 50-150 % of
// the length and of the extra latency - a steady line that wobbles now and then.
double SpikeExtra(double now) {
    if (g_spikeMs <= 0 || g_spikeEveryS <= 0) return 0;
    if (!g_spikeRandom) return fmod(now, g_spikeEveryS * 1000.0) < g_spikeLenMs ? g_spikeMs : 0;
    static double s_start = 0, s_end = 0, s_ms = 0;
    if (now >= s_end) {
        auto part = [] { return 0.5 + (Rand() % 1001) / 1000.0; };  // 0.5 .. 1.5
        s_start = (s_end > 0 ? now : now + 2000.0) + g_spikeEveryS * 1000.0 * part();
        s_end = s_start + g_spikeLenMs * part();
        s_ms = g_spikeMs * part();
    }
    return now >= s_start ? s_ms : 0;
}

void LinkSend(int dir, const uint8_t* data, int len) {
    if (g_mode != 2) ++g_sent;  // UDP counts its sends in Send(); here it only delays arrivals
    if ((int)(Rand() % 100) < g_lossPct) {
        ++g_lost;
        return;
    }
    double now = NowMs();
    double extra = SpikeExtra(now);
    if (extra > 0) ++g_spikePackets;
    for (LinkPacket& p : g_link[dir]) {
        if (p.used) continue;
        p.used = true;
        p.at = now + g_latencyMs + extra +
               (g_jitterMs > 0 ? (double)(Rand() % (unsigned)(g_jitterMs * 100)) / 100.0 : 0);
        p.len = len;
        memcpy(p.data, data, len);
        return;
    }
    ++g_lost;  // link full
}

// Earliest packet that is due, or 0.
int LinkRecv(int dir, uint8_t* out) {
    double now = NowMs();
    LinkPacket* best = nullptr;
    for (LinkPacket& p : g_link[dir]) {
        if (p.used && p.at <= now && (!best || p.at < best->at)) best = &p;
    }
    if (!best) return 0;
    best->used = false;
    memcpy(out, best->data, best->len);
    return best->len;
}

// ---- UDP link (mode 2) ---------------------------------------------------------------------
// One nonblocking socket bound at startup. Each datagram starts with the fight
// id, so packets left over from another fight are ignored.
SOCKET g_sock = INVALID_SOCKET;
sockaddr_in g_remoteAddr = {};
unsigned g_udpDropped = 0;

bool UdpOpen() {
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return false;
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock == INVALID_SOCKET) return false;
    sockaddr_in local = {};
    local.sin_family = AF_INET;
    local.sin_port = htons((u_short)g_localPort);
    // Other side on this PC: listen on loopback only (no firewall prompt).
    bool loopback = strncmp(g_remoteHost, "127.", 4) == 0;
    local.sin_addr.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(g_sock, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        Log("netplay: UDP bind to port %d failed (error %d)", g_localPort, WSAGetLastError());
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
        return false;
    }
    u_long nb = 1;
    ioctlsocket(g_sock, FIONBIO, &nb);
    g_remoteAddr.sin_family = AF_INET;
    g_remoteAddr.sin_port = htons((u_short)g_remotePort);
    if (inet_pton(AF_INET, g_remoteHost, &g_remoteAddr.sin_addr) != 1) {
        Log("netplay: bad remote address '%s'", g_remoteHost);
        return false;
    }
    return true;
}

// Transport for the netplay packets: the fake link (mode 1) or UDP (mode 2).
void Send(const uint8_t* data, int len) {
    if (g_mode == 1) {
        LinkSend(0, data, len);
        return;
    }
    if (g_sock == INVALID_SOCKET) return;
    uint8_t buf[1 + kMaxPacket];
    if (len > kMaxPacket) return;
    buf[0] = (uint8_t)g_fightId;
    memcpy(buf + 1, data, len);
    ++g_sent;
    sendto(g_sock, reinterpret_cast<const char*>(buf), len + 1, 0, reinterpret_cast<sockaddr*>(&g_remoteAddr),
           sizeof(g_remoteAddr));
}

int Recv(uint8_t* out) {
    if (g_mode == 1) return LinkRecv(1, out);
    if (g_sock == INVALID_SOCKET) return 0;
    uint8_t buf[2048];
    for (;;) {
        int n = recv(g_sock, reinterpret_cast<char*>(buf), sizeof(buf), 0);
        if (n <= 1) break;  // nothing waiting (or an error such as "port unreachable")
        if (n - 1 > kMaxPacket) continue;  // not one of ours
        if (buf[0] != (uint8_t)g_fightId) {
            ++g_udpDropped;
            continue;
        }
        if (!g_udpSim) {
            memcpy(out, buf + 1, n - 1);
            return n - 1;
        }
        // udp_sim: arriving packets wait in the simulated link (latency,
        // jitter, loss, spikes) before the netplay code sees them. Each game
        // delays what it receives, so the round trip is twice sim_latency_ms.
        LinkSend(1, buf + 1, n - 1);
    }
    return g_udpSim ? LinkRecv(1, out) : 0;
}

// ---- packets ---------------------------------------------------------------------------------
// 1 input: u8 type, i32 first frame, u8 count, i32 ack (sender's highest
//          contiguous frame received from the other side), then per frame
//          u8 tag (0 = same as the previous frame in this packet, 1 = state
//          follows) + 0x34 bytes. The first frame is always sent in full.
// 2 ping, 3 pong: u8 type, f64 send time
// 5 checksum: u8 type, i32 frame, u32 value (see NetplayNoteChecksum)
// 6 time sync: u8 type, i32 frame advantage x100 (see NetplayShouldWait)
// 7 GekkoNet: u8 type, then a packet of GekkoNet's own (engine=1; it replaces 1 and 6)
enum : uint8_t { kPktInput = 1, kPktPing = 2, kPktPong = 3, kPktChecksum = 5, kPktTimeSync = 6, kPktGekko = 7 };

int WriteInputs(uint8_t* p, const In* ring, int from, int top, int ack) {
    if (from < 0) from = 0;
    int n = top - from + 1;
    if (n > kMaxSend) n = kMaxSend;  // oldest unacked first: they unblock the other side
    if (n < 0) n = 0;
    p[0] = kPktInput;
    memcpy(p + 1, &from, 4);
    p[5] = (uint8_t)n;
    memcpy(p + 6, &ack, 4);
    int len = 10;
    for (int i = 0; i < n; ++i) {
        const In& in = ring[(from + i) % kRingIn];
        if (i > 0 && Same(in, ring[(from + i - 1) % kRingIn])) {
            p[len++] = 0;
        } else {
            p[len++] = 1;
            memcpy(p + len, in.s, kStateBytes);
            len += kStateBytes;
        }
    }
    return len;
}

// Appends the contiguous part of an input packet to `ring` (top = highest
// contiguous frame held). Returns the first newly added frame, or -1.
int ReadInputs(const uint8_t* p, int len, In* ring, int* top, int* ackOut) {
    if (len < 10) return -1;
    int from, ack;
    memcpy(&from, p + 1, 4);
    int n = p[5];
    memcpy(&ack, p + 6, 4);
    if (ack > *ackOut) *ackOut = ack;
    if (from > *top + 1) return -1;  // gap: wait for a resend
    int first = -1, pos = 10;
    In cur = {};
    for (int i = 0; i < n; ++i) {
        if (pos >= len) return first;
        uint8_t tag = p[pos++];
        if (tag == 1) {
            if (pos + kStateBytes > len) return first;
            memcpy(cur.s, p + pos, kStateBytes);
            pos += kStateBytes;
        } else if (i == 0) {
            return -1;  // malformed
        }
        int f = from + i;
        if (f <= *top) continue;
        ring[f % kRingIn] = cur;
        *top = f;
        if (first < 0) first = f;
    }
    return first;
}

// ---- session ---------------------------------------------------------------------------------
bool g_session = false;
void* g_localIn = nullptr;
void* g_remoteIn = nullptr;
void* g_localQ = nullptr;
void* g_remoteQ = nullptr;

In g_local[kRingIn];   // our inputs by frame
int g_localTop = -1;
In g_remote[kRingIn];  // confirmed remote inputs
int g_remoteTop = -1;  // highest contiguous confirmed remote frame
In g_used[kRingIn];    // remote input the latest latch of each frame used
int g_usedTop = -1;
int g_peerAck = -1;    // highest frame of ours the other side confirmed
DWORD g_lingerUntil = 0;  // after a fight: resend our last inputs until then (NetplayOnFrame)
In g_localState;       // local device state (last event, canonical)
In g_p2State;          // P2's controller on this machine (simulated opponent, source 1)
int g_latch = -1;
int g_lastLatched = -1;  // highest frame latched this fight (g_latch is -1 between latches)
int g_loggedStates = 0;
float g_ping = -1;

// Desync detection: per-frame checksums of the simulation (the fight random
// numbers drawn in the step: count and running hash). A frame's value is
// final once its remote input is confirmed and it is past rollback reach;
// then both sides send it and compare.
constexpr int kCk = 128;
constexpr int kCkEvery = 1;   // checksum every frame (desync hunting: first diverging frame exactly)
constexpr int kCkLag = 12;    // ...sent this many frames after it ran
struct Ck {
    int frame;
    uint32_t mine, theirs;
    bool haveMine, mineFinal, haveTheirs, compared;
    uint32_t inMine, inTheirs;  // hash of the inputs both players were fed on this frame (P1 then P2)
    uint32_t chMine, chTheirs;  // fingerprint of both character objects (pointer-normalized)
};
// Inputs the latest latch of each frame fed each player (desync hunting).
uint8_t g_fedP1[kCk][kStateBytes], g_fedP2[kCk][kStateBytes];
int g_fedFrame[kCk];

uint32_t FedHash(int f) {
    if (g_fedFrame[f % kCk] != f) return 0;
    uint32_t h = 2166136261u;
    for (int i = 0; i < kStateBytes; ++i) h = (h ^ g_fedP1[f % kCk][i]) * 16777619u;
    for (int i = 0; i < kStateBytes; ++i) h = (h ^ g_fedP2[f % kCk][i]) * 16777619u;
    return h;
}
Ck g_ck[kCk];
unsigned g_ckMatched = 0, g_ckDesyncs = 0;

// Time sync (GGPO-style): each side estimates how many frames it runs ahead of
// the other and tells the other side. The one further ahead freezes single
// frames (at most one per kSyncEvery) until both are level, so rollbacks are
// shared instead of one side doing all of them and stalling.
constexpr unsigned kSyncEvery = 10;
float g_remoteAdv = 0;
bool g_haveRemoteAdv = false;
unsigned g_lastSyncWait = 0, g_syncWaits = 0, g_totalSyncWaits = 0;
float g_lastLocalAdv = 0;
bool g_stretching = false;  // time sync is slowing this side down (no catch-up frames meanwhile)

float LocalAdvantage(unsigned n) {
    // The other side sends its input for frame F + delay while at frame F, so
    // it has reached about (g_remoteTop - delay), plus half the ping since then.
    float half = g_ping > 0 ? g_ping / 2.f / 16.667f : 0.f;
    return (float)n - (float)(g_remoteTop - g_delay) - half;
}
int g_firstDesync = -1;

Ck& CkFor(int f) {
    Ck& c = g_ck[f % kCk];
    if (c.frame != f) c = {f, 0, 0, false, false, false, false};
    return c;
}

void CkCompare(Ck& c) {
    if (c.compared || !c.mineFinal || !c.haveTheirs) return;
    c.compared = true;
    if (c.inTheirs && c.inMine != c.inTheirs) {
        static unsigned s_inLogs = 0;
        if (s_inLogs++ < 8) {
            uint32_t p1, p2;
            memcpy(&p1, g_fedP1[c.frame % kCk], 4);
            memcpy(&p2, g_fedP2[c.frame % kCk], 4);
            Log("netplay: INPUTS DIFFER at frame %d - the two games fed different inputs (here P1 %08X, P2 %08X; "
                "hash here %08X, other side %08X)",
                c.frame, p1, p2, c.inMine, c.inTheirs);
        }
    }
    if (c.chMine && c.chTheirs && c.chMine != c.chTheirs) {
        static unsigned s_chFight = 0;
        if (s_chFight != g_fightId) {  // first per fight: the characters' memory to files, for a byte diff
            s_chFight = g_fightId;
            Log("netplay: CHARACTERS DIFFER first at frame %d (fingerprint here %08X, other side %08X)", c.frame,
                c.chMine, c.chTheirs);
            RollbackWriteCharDump((unsigned)c.frame);
            if (c.frame > 0) RollbackWriteCharDump((unsigned)c.frame - 1);
        }
    }
    static int s_lastFrame = -10, s_run = 0;
    static unsigned s_runFight = 0;
    static bool s_runDumped = false;
    if (s_runFight != g_fightId) {
        s_runFight = g_fightId;
        s_runDumped = false;
        s_run = 0;
    }
    bool next = c.frame == s_lastFrame + 1;
    s_lastFrame = c.frame;
    if (c.mine == c.theirs) {
        ++g_ckMatched;
        s_run = 0;
        return;
    }
    s_run = next ? s_run + 1 : 1;
    if (s_run == 5 && !s_runDumped && g_firstDesync >= 0) {
        // A lasting divergence (not a short blip): its first frames, in detail.
        s_runDumped = true;
        Log("netplay: LASTING DESYNC from frame %d - random draws around its start:", c.frame - 4);
        RollbackDumpFrames((unsigned)(c.frame > 7 ? c.frame - 7 : 0), (unsigned)(c.frame - 3));
    }
    ++g_ckDesyncs;
    if (g_firstDesync < 0) {
        g_firstDesync = c.frame;
        Log("netplay: FIRST DESYNC at frame %d - random draws of the frames up to it (compare with the other game's log):",
            c.frame);
        RollbackDumpFrames((unsigned)(c.frame > 3 ? c.frame - 3 : 0), (unsigned)c.frame);
        RollbackDumpEvents();  // rollbacks, freezes, catch-ups, saves around it
        // The characters' memory of the frames before it, for an offline diff.
        for (int f = c.frame - 50; f <= c.frame; ++f)
            if (f >= 0) RollbackWriteCharDump((unsigned)f);
    }
    if (g_ckDesyncs <= 10)
        Log("netplay: DESYNC at frame %d - checksum here %08X, other side %08X", c.frame, c.mine, c.theirs);
}

// The simulated opponent: a peer with its own frame counter and the same
// rules (input delay, prediction window), talking to us over the fake link.
int p_frame = 0;
In p_local[kRingIn];
int p_localTop = -1;
In p_remote[kRingIn];  // our inputs as the peer has received them
int p_remoteTop = -1;
int p_ackFromUs = -1;

// stats (since the last log line)
unsigned g_liveFrames = 0, g_rollbacks = 0, g_resimFrames = 0, g_maxDepth = 0, g_stalls = 0;
double g_rollbackMs = 0, g_rollbackMaxMs = 0;
unsigned g_saves = 0, g_workFrames = 0, g_workOverBudget = 0, g_catchUps = 0;
double g_saveMs = 0, g_workMs = 0, g_workMaxMs = 0;
unsigned g_totalRollbacks = 0, g_totalStalls = 0, g_totalFrames = 0;

void ResolvePlayers(void** p1, void** p2, int* s1, int* s2) {
    *p1 = *p2 = nullptr;
    *s1 = *s2 = -1;
    __try {
        uintptr_t app = *static_cast<uintptr_t*>(GameRva(kAppGlobal));
        uintptr_t mgr = *static_cast<uintptr_t*>(GameRva(kInputMgrGlobal));
        if (!app || !mgr || *reinterpret_cast<int*>(app + 0x9E0) != 0) return;
        uintptr_t set = *reinterpret_cast<uintptr_t*>(app + 0x9E4);
        if (!set) return;
        *s1 = *reinterpret_cast<int*>(set + 0x994C);
        *s2 = *reinterpret_cast<int*>(set + 0xE7F4);
        if (*s1 >= 0 && *s1 < 8) *p1 = *reinterpret_cast<void**>(mgr + 4 + *s1 * 4);
        if (*s2 >= 0 && *s2 < 8) *p2 = *reinterpret_cast<void**>(mgr + 4 + *s2 * 4);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *p1 = *p2 = nullptr;
    }
}

void* QueueOf(void* in) { return in ? static_cast<uint8_t*>(in) + kQueueOffset : nullptr; }

// ---- device read ------------------------------------------------------------------------------
// The input thread (0x2C26F0) builds each new device state with
// RDefaultInput::v12 (0x300420, thiscall(this, out, prev), ret 8) from the
// previous one: the last queued state, or - queue empty - the RInput's
// current state at +0x1B4. In a netplay fight +0x1B4 holds the delayed,
// injected input, so the device read started from the wrong state: presses
// went missing and releases were lost (a held crouch). For the two players'
// objects, v12 now starts from the last state really read from the device.
constexpr uint32_t kPadRead = 0x300420;
constexpr unsigned kCurStateOffset = 0x1B4;
using PadReadFn = void(__fastcall*)(void* self, void* edx, void* out, void* prev);
PadReadFn g_padRead = nullptr;
SRWLOCK g_trueLock = SRWLOCK_INIT;
uint8_t g_trueLocal[kStateBytes], g_trueRemote[kStateBytes];  // last real device state per player
unsigned g_prevSubstituted = 0;
unsigned g_multiPops = 0, g_taps = 0;  // frames with more than one queued event; taps kept
unsigned g_blockedPops = 0;            // reads of the players' queues from outside the latch

DWORD g_mainTid = 0;  // render/main thread (set when a fight session starts)
unsigned g_mainPadReads = 0;

void __fastcall Hook_PadRead(void* self, void* edx, void* out, void* prev) {
    // The fight itself reading a player's controller directly (main thread):
    // that bypasses the input delay - the local player's press showed up 2
    // frames early in one game only (two-game test, frame 650). It gets the
    // latched state the fight runs on instead.
    // (Reverted: the only such caller is the regular poll 0x2C273D, which runs
    // on the main thread inside appUpdate - not a separate reader.)
    if (false && g_session && GetCurrentThreadId() == g_mainTid && (self == g_localIn || self == g_remoteIn)) {
        memcpy(out, static_cast<uint8_t*>(self) + kCurStateOffset, kStateBytes);
        if (g_mainPadReads++ < 8) {
            static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            Log("netplay: the game read the %s player's controller directly (from 0x%06X) - given the latched input",
                self == g_localIn ? "local" : "remote", (unsigned)(reinterpret_cast<uintptr_t>(_ReturnAddress()) - base));
        }
        return;
    }
    if (g_session && prev == static_cast<uint8_t*>(self) + kCurStateOffset &&
        (self == g_localIn || self == g_remoteIn)) {
        uint8_t copy[kStateBytes];
        AcquireSRWLockShared(&g_trueLock);
        memcpy(copy, self == g_localIn ? g_trueLocal : g_trueRemote, kStateBytes);
        ReleaseSRWLockShared(&g_trueLock);
        ++g_prevSubstituted;
        g_padRead(self, edx, out, copy);
        return;
    }
    g_padRead(self, edx, out, prev);
}

// ---- direct device checks ----------------------------------------------------------------------
// The character's input (0x670910, and the pressed/released helpers 0x671D90 /
// 0x671F80) ORs two things: the buttons in the RInput's state at +0x1B4 (the
// delayed, exchanged input) and a direct look at the controller's / keyboard's
// live key table (0x6CC2B0 - bytes at +0x3E7 held, +0x4B6 pressed), reached
// through RInput vfunc 13 (+0x34, thiscall(this, out), ret 4). That second
// part skips the input delay: in the two-game test the owner's character saw
// a press 2 frames before the other game did (first desync). The game's own
// online input class (RNetInput, slot 13 = 0x13E7D0) returns nothing here, so
// during a netplay fight the two players' inputs do the same.
constexpr uint32_t kDeviceLookup = 0x300E40;  // RDefaultInput vfunc 13
using DeviceLookupFn = void**(__fastcall*)(void* self, void* edx, void** out);
DeviceLookupFn g_deviceLookup = nullptr;
unsigned g_deviceLookupsBlocked = 0;

void** __fastcall Hook_DeviceLookup(void* self, void* edx, void** out) {
    if (g_session && (self == g_localIn || self == g_remoteIn)) {
        if (g_deviceLookupsBlocked++ == 0) Log("netplay: direct controller checks off for the two players (as online)");
        *out = nullptr;
        return out;
    }
    return g_deviceLookup(self, edx, out);
}

In Predict(int f) {
    if (f <= g_remoteTop) return g_remote[f % kRingIn];
    if (g_remoteTop >= 0) return g_remote[g_remoteTop % kRingIn];
    return In{};
}

void PeerSend() {
    uint8_t pkt[kMaxPacket];
    int len = WriteInputs(pkt, p_local, p_ackFromUs + 1, p_localTop, p_remoteTop);
    LinkSend(1, pkt, len);
}

// One presented frame of the simulated opponent.
void PeerStep() {
    uint8_t pkt[kMaxPacket];
    int len;
    while ((len = LinkRecv(0, pkt)) > 0) {
        if (pkt[0] == kPktInput) {
            ReadInputs(pkt, len, p_remote, &p_remoteTop, &p_ackFromUs);
        } else if (pkt[0] == kPktPing) {
            pkt[0] = kPktPong;
            LinkSend(1, pkt, len);
        }
    }
    // The peer advances when its own prediction window allows (it stalls too).
    if (p_frame > p_remoteTop + kMaxAhead) {
        PeerSend();  // resend while waiting
        return;
    }
    int f = p_frame + g_delay;
    In in = {};
    if (g_remoteSource == 1) {
        in = g_p2State;
    } else {
        int src = f - g_echoFrames;
        if (src >= 0 && src <= g_localTop) in = g_local[src % kRingIn];
    }
    p_local[f % kRingIn] = in;
    p_localTop = f;
    ++p_frame;
    PeerSend();
}

void LogStats(const char* when) {
    if (!g_liveFrames && !g_rollbacks) return;
    Log("netplay %s: %u frames, %u rollbacks (%u frames re-simulated, deepest %u, avg %.2f ms, max %.2f ms), %u "
        "stalls | ping %.0f ms | packets sent %u, lost %u | remote confirmed to %d, local %d | device reads from the "
        "true state %u | frames with queued backlog %u, taps kept %u | outside reads blocked %u",
        when, g_liveFrames, g_rollbacks, g_resimFrames, g_maxDepth, g_rollbacks ? g_rollbackMs / g_rollbacks : 0.0,
        g_rollbackMaxMs, g_stalls, g_ping, g_sent, g_lost, g_remoteTop, g_localTop, g_prevSubstituted, g_multiPops, g_taps, g_blockedPops);
    Log("netplay %s: saves on %u of %u frames (avg %.2f ms) | netplay work per frame avg %.2f ms, max %.2f ms, %u "
        "frames over 16.7 ms | catch-up frames (run without their own present) %u",
        when, g_saves, g_liveFrames, g_saves ? g_saveMs / g_saves : 0.0, g_workFrames ? g_workMs / g_workFrames : 0.0,
        g_workMaxMs, g_workOverBudget, g_catchUps);
    if (g_mode == 2)
        Log("netplay %s: time sync - frames ahead here %.1f, other side %.1f; %u frames frozen to let it catch up | "
            "checksums matched %u, desyncs %u",
            when, g_lastLocalAdv, g_remoteAdv, g_syncWaits, g_ckMatched, g_ckDesyncs);
    if (g_spikePackets) Log("netplay %s: %u arriving packets got the spike latency", when, g_spikePackets);
    g_spikePackets = 0;
    g_syncWaits = 0;
    g_saves = g_workFrames = g_workOverBudget = g_catchUps = 0;
    RollbackLogResimProfile();
    SaveStateLogCopyBreakdown();  // where save and load time goes (per region, per phase)
    g_saveMs = g_workMs = g_workMaxMs = 0;
    g_prevSubstituted = g_multiPops = g_taps = g_blockedPops = 0;
    g_liveFrames = g_rollbacks = g_resimFrames = g_maxDepth = g_stalls = 0;
    g_rollbackMs = g_rollbackMaxMs = 0;
    g_sent = g_lost = 0;
}

// ---- replays ----------------------------------------------------------------------------------
// Recording ([replay] record=1, modes 1 and 2): every frame that has become
// final (remote input confirmed, checksum sent - kCkLag frames after it ran)
// is kept with both players' inputs and its sync checksum; the last few
// frames are added at the fight's end from what the fight used. The file is
// written to replays\ when the fight ends.
// Playback (mode 3, [replay] file=): both players are fed from the file
// through the same latch as netplay; every frame's checksum is compared with
// the recording (first mismatch = "diverged").
// File: ReplayHeader, then per frame a tag byte (bit 0 P1 input follows,
// bit 1 P2 input follows, bit 2 checksum follows) + those parts; an input not
// sent is the same as the previous frame's.
struct ReplayHeader {
    char magic[4];  // "BSRP"
    uint32_t version, gameBuild, frames, p1Class, p2Class, delay, sourceMode;
    uint32_t reserved[8];
};
struct RepFrame {
    In p1, p2;
    uint32_t ck;
    bool haveCk;
};
bool g_recordReplays = true;     // [replay] record
wchar_t g_replayFile[MAX_PATH];  // [replay] file (mode 3)
wchar_t g_gameDir[MAX_PATH];
RepFrame* g_rep = nullptr;  // the fight being recorded, or the loaded replay (mode 3)
int g_repN = 0, g_repCap = 0;
int g_repNext = 0;  // recording: next frame to add
ReplayHeader g_repHdr = {};
int g_repDiverged = -1, g_repMatched = 0;
bool g_repEndLogged = false, g_repClassChecked = false;

// Scripted-rollback test ([replay] rollback_test=1, mode 3): the last
// rollback_lag frames count as unconfirmed (so they are saved as in netplay),
// and on average every rollback_every frames a seeded generator picks a
// rollback of 1..rollback_lag frames - the same file and seed always give
// the same rollbacks. A frame is compared with the recording once no rollback
// can reach it any more.
bool g_rbTest = false;
int g_rbEvery = 6, g_rbLag = 8;
uint32_t g_rbSeed = 1, g_rbRng = 1;
unsigned g_rbForced = 0;
// Scripted frozen frames (rollback_freeze_every > 0): on average every that
// many frames, a burst of 1..rollback_freeze_max frozen frames (the game draws
// without advancing, as in a netplay stall), from their own seeded generator.
int g_fzEvery = 0, g_fzMax = 4;
uint32_t g_fzRng = 1;
int g_fzLeft = 0;
unsigned g_fzFrames = 0;
uint32_t FzRand() {
    g_fzRng ^= g_fzRng << 13;
    g_fzRng ^= g_fzRng >> 17;
    g_fzRng ^= g_fzRng << 5;
    return g_fzRng;
}
bool ScriptedFreeze(unsigned frame) {
    if (g_fzEvery <= 0 || frame < 16) return false;
    if (g_fzLeft == 0 && FzRand() % (uint32_t)g_fzEvery == 0) g_fzLeft = 1 + (int)(FzRand() % (uint32_t)g_fzMax);
    if (g_fzLeft == 0) return false;
    --g_fzLeft;
    ++g_fzFrames;
    return true;
}

// Real-time disturbance ([replay] disturb_every > 0, mode 3): on average every
// that many frames the game thread sleeps 1..disturb_max_ms before the frame
// (seeded, disturb_seed). Audio, loading and the frame clock run on while the
// fight does not, as with a slow PC or a stall - anything in the fight that
// follows real time instead of fight frames then shows up as a DIVERGED
// replay. Catch-up frames (two updates, one draw) happen as in netplay.
int g_dsEvery = 0, g_dsMax = 40;
uint32_t g_dsRng = 1;
unsigned g_dsCount = 0, g_dsMs = 0;
void ScriptedDelay(unsigned frame) {
    if (g_dsEvery <= 0 || frame < 16) return;
    g_dsRng ^= g_dsRng << 13;
    g_dsRng ^= g_dsRng >> 17;
    g_dsRng ^= g_dsRng << 5;
    if (g_dsRng % (uint32_t)g_dsEvery != 0) return;
    int ms = 1 + (int)((g_dsRng >> 8) % (uint32_t)g_dsMax);
    ++g_dsCount;
    g_dsMs += ms;
    Sleep(ms);
}

uint32_t RbRand() {
    g_rbRng ^= g_rbRng << 13;
    g_rbRng ^= g_rbRng >> 17;
    g_rbRng ^= g_rbRng << 5;
    return g_rbRng;
}

// Netplay poll in playback: the frame a scripted rollback goes back to, or -1.
int ScriptedRollback(unsigned nextFrame) {
    if (!g_rbTest || nextFrame < 16u + (unsigned)g_rbLag) return -1;
    if (RbRand() % (uint32_t)g_rbEvery != 0) return -1;
    int depth = 1 + (int)(RbRand() % (uint32_t)g_rbLag);
    ++g_rbForced;
    return (int)nextFrame - depth;
}

bool RepPush(const RepFrame& f) {
    if (g_repN == g_repCap) {
        int cap = g_repCap ? g_repCap * 2 : 8192;
        auto grown = static_cast<RepFrame*>(realloc(g_rep, cap * sizeof(RepFrame)));
        if (!grown) return false;
        g_rep = grown;
        g_repCap = cap;
    }
    g_rep[g_repN++] = f;
    return true;
}

// Adds frames up to f (inclusive): our input from the local ring, the other
// player's confirmed input (or, beyond the confirmed frames at the fight's
// end, the input the fight last used).
uint32_t g_recClasses[2] = {};  // the fighters' classes, taken while the fight runs

void RecordUpTo(int f) {
    if (!g_recClasses[0] && f >= 40) RollbackCharClasses(g_recClasses);
    if (!g_recordReplays || g_mode == 3) return;
    for (; g_repNext <= f; ++g_repNext) {
        int k = g_repNext;
        if (k < 0) continue;
        In mine = g_local[k % kRingIn];
        In theirs = k <= g_remoteTop ? g_remote[k % kRingIn] : g_used[k % kRingIn];
        const Ck& c = g_ck[k % kCk];
        RepFrame r;
        r.p1 = g_side == 1 ? mine : theirs;
        r.p2 = g_side == 1 ? theirs : mine;
        r.haveCk = c.frame == k && c.haveMine;
        r.ck = r.haveCk ? c.mine : 0;
        if (!RepPush(r)) return;
    }
}

void WriteReplayFile() {
    if (!g_recordReplays || g_mode == 3 || g_repN <= 0) return;
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    wsprintfW(dir, L"%sreplays", g_gameDir);
    CreateDirectoryW(dir, nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wsprintfW(path, L"%s\\replay-%04d%02d%02d-%02d%02d%02d.bsr", dir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
              t.wSecond);
    ReplayHeader h = {};
    memcpy(h.magic, "BSRP", 4);
    h.version = 1;
    h.gameBuild = (uint32_t)kSupportedPeTimestamp;
    h.frames = (uint32_t)g_repN;
    h.p1Class = g_recClasses[0];  // taken during the fight (at its end the objects are being torn down)
    h.p2Class = g_recClasses[1];
    h.delay = (uint32_t)g_delay;
    h.sourceMode = (uint32_t)g_mode;
    size_t cap = sizeof(h) + (size_t)g_repN * (1 + 2 * kStateBytes + 4);
    auto buf = static_cast<uint8_t*>(malloc(cap));
    if (!buf) return;
    memcpy(buf, &h, sizeof(h));
    size_t len = sizeof(h);
    In p1 = {}, p2 = {};
    for (int i = 0; i < g_repN; ++i) {
        const RepFrame& r = g_rep[i];
        uint8_t tag = 0;
        if (i == 0 || !Same(r.p1, p1)) tag |= 1;
        if (i == 0 || !Same(r.p2, p2)) tag |= 2;
        if (r.haveCk) tag |= 4;
        buf[len++] = tag;
        if (tag & 1) {
            memcpy(buf + len, r.p1.s, kStateBytes);
            len += kStateBytes;
        }
        if (tag & 2) {
            memcpy(buf + len, r.p2.s, kStateBytes);
            len += kStateBytes;
        }
        if (tag & 4) {
            memcpy(buf + len, &r.ck, 4);
            len += 4;
        }
        p1 = r.p1;
        p2 = r.p2;
    }
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD w = 0;
    bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, buf, (DWORD)len, &w, nullptr) && w == len;
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    free(buf);
    Log("replay: %s %ls - %d frames, %u KB, characters %06X vs %06X", ok ? "saved" : "COULD NOT SAVE", path, g_repN,
        (unsigned)(len / 1024), h.p1Class, h.p2Class);
}

bool LoadReplayFile() {
    wchar_t path[MAX_PATH];
    if (g_replayFile[0] && g_replayFile[1] == L':')
        lstrcpynW(path, g_replayFile, MAX_PATH);
    else
        wsprintfW(path, L"%s%s", g_gameDir, g_replayFile);
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        Log("replay: cannot open %ls (set [replay] file=)", path);
        return false;
    }
    DWORD size = GetFileSize(f, nullptr), got = 0;
    auto buf = static_cast<uint8_t*>(malloc(size ? size : 1));
    bool read = buf && ReadFile(f, buf, size, &got, nullptr) && got == size;
    CloseHandle(f);
    if (!read || size < sizeof(ReplayHeader) || memcmp(buf, "BSRP", 4) != 0) {
        Log("replay: %ls is not a replay file", path);
        free(buf);
        return false;
    }
    memcpy(&g_repHdr, buf, sizeof(g_repHdr));
    if (g_repHdr.version != 1) Log("replay: %ls has version %u (expected 1) - trying anyway", path, g_repHdr.version);
    if (g_repHdr.gameBuild != (uint32_t)kSupportedPeTimestamp)
        Log("replay: WARNING - recorded with another game build (%u)", g_repHdr.gameBuild);
    g_repN = 0;
    size_t pos = sizeof(ReplayHeader);
    In p1 = {}, p2 = {};
    for (uint32_t i = 0; i < g_repHdr.frames && pos < size; ++i) {
        uint8_t tag = buf[pos++];
        RepFrame r = {};
        if (tag & 1) {
            if (pos + kStateBytes > size) break;
            memcpy(p1.s, buf + pos, kStateBytes);
            pos += kStateBytes;
        }
        if (tag & 2) {
            if (pos + kStateBytes > size) break;
            memcpy(p2.s, buf + pos, kStateBytes);
            pos += kStateBytes;
        }
        if (tag & 4) {
            if (pos + 4 > size) break;
            memcpy(&r.ck, buf + pos, 4);
            pos += 4;
            r.haveCk = true;
        }
        r.p1 = p1;
        r.p2 = p2;
        if (!RepPush(r)) break;
    }
    free(buf);
    Log("replay: loaded %ls - %d of %u frames, characters %06X vs %06X, recorded in mode %u with delay %u", path, g_repN,
        g_repHdr.frames, g_repHdr.p1Class, g_repHdr.p2Class, g_repHdr.sourceMode, g_repHdr.delay);
    return g_repN > 0;
}

// Playback, once per live frame: the previous frame has run - compare its
// checksum with the recording; check the characters once they are known.
void ReplayCheck(unsigned frame) {
    int f = (int)frame - 1 - (g_rbTest ? g_rbLag : 0);  // rollback test: only frames no rollback can reach
    if (f >= 0 && f < g_repN && g_rep[f].haveCk) {
        const Ck& c = g_ck[f % kCk];
        if (c.frame == f && c.haveMine) {
            if (c.mine == g_rep[f].ck) {
                ++g_repMatched;
            } else if (g_repDiverged < 0) {
                g_repDiverged = f;
                Log("replay: DIVERGED at frame %d - checksum %08X, the recording has %08X (%d frames matched before)", f,
                    c.mine, g_rep[f].ck, g_repMatched);
            }
        }
    }
    if (f > 0 && f % 600 == 0 && g_repDiverged < 0)
        Log("replay: frame %d of %d - all %d checked frames match the recording", f, g_repN, g_repMatched);
    if (!g_repClassChecked && frame >= 40) {
        uint32_t cls[2];
        if (RollbackCharClasses(cls)) {
            g_repClassChecked = true;
            if (g_repHdr.p1Class && (cls[0] != g_repHdr.p1Class || cls[1] != g_repHdr.p2Class))
                Log("replay: WARNING - this fight is %06X vs %06X, the recording is %06X vs %06X: pick the same "
                    "characters (and sides)",
                    cls[0], cls[1], g_repHdr.p1Class, g_repHdr.p2Class);
            else
                Log("replay: characters match the recording");
        }
    }
}

// ---- scripted local input (two-copy test without controllers) ---------------------------------
// [netplay] local_input=2: this copy's player replays its side's inputs from
// [replay] file, frame by frame (looping at the end). local_input=3: random
// mashing - each input is a state picked at random from the file (either
// player), held for 1..input_hold_max frames; [netplay] input_seed picks the
// sequence. The file's characters don't have to match the fight.
RepFrame* g_srcRep = nullptr;
int g_srcN = 0;
uint32_t g_inRng = 1;
int g_holdMax = 12;
In g_held = {};
int g_heldLeft = 0;
uint32_t g_inSeed = 1;
unsigned g_inFight = 0;  // fights started this session (reseeds per fight)

// Each fight starts its own sequence (seed, fight number, side): fight N is
// the same fight in every run. Carrying the generator over from the previous
// fight made fight 2 depend on how many frames ran around fight 1's end.
void ReseedInputs() {
    g_inRng = (g_inSeed * 2654435761u) ^ (uint32_t)g_side * 0x9E3779B9u ^ (g_inFight * 0x85EBCA6Bu);
    if (!g_inRng) g_inRng = 1;
    g_heldLeft = 0;
    g_held = {};
}

uint32_t InRand() {
    uint32_t x = g_inRng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return g_inRng = x;
}

bool LoadInputSource(uint32_t seed) {
    if (!LoadReplayFile()) return false;
    g_srcRep = g_rep;  // the recorder starts its own buffer
    g_srcN = g_repN;
    g_rep = nullptr;
    g_repN = g_repCap = 0;
    g_repHdr = {};
    g_inSeed = seed;
    ReseedInputs();
    return true;
}

In ScriptedLocalInput(int f) {
    if (g_localSource == 2) {
        const RepFrame& r = g_srcRep[f % g_srcN];
        return g_side == 1 ? r.p1 : r.p2;
    }
    if (g_heldLeft-- <= 0) {
        uint32_t x = InRand();
        const RepFrame& r = g_srcRep[x % (uint32_t)g_srcN];
        g_held = (InRand() & 1) ? r.p1 : r.p2;
        g_heldLeft = (int)(InRand() % (uint32_t)g_holdMax);
    }
    return g_held;
}

// Pings, time sync and checksums (both engines). false = another packet type.
bool HandleOwnPacket(uint8_t* pkt, int len) {
    if (pkt[0] == kPktPing && g_mode == 2 && len >= 9) {
        pkt[0] = kPktPong;
        Send(pkt, 9);
        return true;
    }
    if (pkt[0] == kPktPong && len >= 9) {
        double t0;
        memcpy(&t0, pkt + 1, 8);
        g_ping = (float)(NowMs() - t0);
        return true;
    }
    if (pkt[0] == kPktTimeSync && len >= 5) {
        int v;
        memcpy(&v, pkt + 1, 4);
        g_remoteAdv = (float)v / 100.f;
        g_haveRemoteAdv = true;
        return true;
    }
    if (pkt[0] == kPktChecksum && len >= 9) {
        int f;
        uint32_t v;
        memcpy(&f, pkt + 1, 4);
        memcpy(&v, pkt + 5, 4);
        if (f >= 0 && g_session) {
            Ck& c = CkFor(f);
            c.theirs = v;
            if (len >= 13) memcpy(&c.inTheirs, pkt + 9, 4);
            if (len >= 17) memcpy(&c.chTheirs, pkt + 13, 4);
            c.haveTheirs = true;
            CkCompare(c);
        }
        return true;
    }
    return false;
}

// ---- GekkoNet (engine=1) ------------------------------------------------------------------------
// GekkoNet (third_party\gekkonet) takes over the input exchange, prediction,
// stalls, time sync and the disconnect timeout. Everything below that stays:
// it asks for "load frame L, run L+1..n-1 again, run n", which GkPoll turns into
// the answers the rollback driver already asks for (first wrong frame, may
// frame n run). The driver keeps choosing which frames it really saves, so
// GekkoNet's save requests only collect checksums. One session per fight;
// frame numbers are the fight's. Its packets travel as type 7 over our link,
// next to our pings and checksums.
GekkoSession* g_gkS = nullptr;
int g_gkMe = 0;             // our player handle (0 = P1, 1 = P2)
bool g_gkAdvance = false;   // the last update asked for the live frame
bool g_gkWait = false;      // time sync: this presented frame is skipped
bool g_gkLost = false;      // GekkoNet dropped the other game
int g_gkInputFor = -1;      // frame our last input was handed over for
unsigned g_gkDesyncs = 0;   // reported by GekkoNet's own check
struct GkCk {
    int frame;
    unsigned* value;  // where GekkoNet wants the frame's checksum
};
GkCk g_gkCk[kCk];
GekkoNetResult* g_gkIn[256];

void GkSend(GekkoNetAddress*, const char* data, int length) {
    uint8_t pkt[kMaxPacket];
    if (length <= 0 || length + 1 > kMaxPacket) {
        Log("netplay: GekkoNet packet of %d bytes not sent (too long)", length);
        return;
    }
    pkt[0] = kPktGekko;
    memcpy(pkt + 1, data, length);
    Send(pkt, length + 1);
}

GekkoNetResult** GkReceive(int* length) {
    *length = 0;
    uint8_t pkt[kMaxPacket];
    int len;
    while (*length < 256 && (len = Recv(pkt)) > 0) {
        if (pkt[0] != kPktGekko) {
            HandleOwnPacket(pkt, len);
            continue;
        }
        if (len < 2) continue;
        auto r = static_cast<GekkoNetResult*>(malloc(sizeof(GekkoNetResult)));
        void* addr = malloc(1);
        void* data = malloc(len - 1);
        if (!r || !addr || !data) {
            free(r), free(addr), free(data);
            break;
        }
        *static_cast<char*>(addr) = 'P';  // one peer: the address says nothing
        memcpy(data, pkt + 1, len - 1);
        r->addr = {addr, 1};
        r->data = data;
        r->data_len = (unsigned)(len - 1);
        g_gkIn[(*length)++] = r;
    }
    return g_gkIn;
}

void GkFree(void* p) { free(p); }
GekkoNetAdapter g_gkAdapter = {GkSend, GkReceive, GkFree};

void GkLog(GekkoLogLevel level, const char* message) {
    static unsigned s_n = 0;
    if (level == GekkoLogError || s_n++ < 200)
        Log("GekkoNet %s: %s", level == GekkoLogError ? "ERROR" : level == GekkoLogWarning ? "warning" : "info", message);
}

void GkClose() {
    if (g_gkS) gekko_destroy(&g_gkS);
    g_gkS = nullptr;
}

bool GkOpen() {
    GkClose();
    g_gkAdvance = g_gkWait = g_gkLost = false;
    g_gkInputFor = -1;
    g_gkDesyncs = 0;
    for (GkCk& c : g_gkCk) c = {-1, nullptr};
    gekko_set_log_callback(GkLog);
    if (!gekko_create(&g_gkS, GekkoGameSession)) return false;
    GekkoConfig c = {};
    c.num_players = 2;
    c.max_input_prediction_window = kMaxAhead;
    c.input_size = kStateBytes;
    c.state_size = 4;  // unused: the states are in our own ring
    c.desync_detection = true;
    gekko_start(g_gkS, &c);
    gekko_net_adapter_set(g_gkS, &g_gkAdapter);
    char peer = 'P';
    GekkoNetAddress addr = {&peer, 1};
    g_gkMe = g_side - 1;
    for (int i = 0; i < 2; ++i) {  // handles in player order on both sides
        int h = i == g_gkMe ? gekko_add_actor(g_gkS, GekkoLocalPlayer, nullptr)
                            : gekko_add_actor(g_gkS, GekkoRemotePlayer, &addr);
        if (h != i) return false;
    }
    gekko_set_local_delay(g_gkS, g_gkMe, (unsigned char)g_delay);
    gekko_set_input_prediction_window(g_gkS, 0);  // the fight's first frames: see kConfirmedOnlyFrames
    gekko_set_disconnect_timeout(g_gkS, 10000);
    return true;
}

void GkSessionEvents() {
    int count = 0;
    GekkoSessionEvent** ev = gekko_session_events(g_gkS, &count);
    for (int i = 0; i < count; ++i) {
        if (ev[i]->type == GekkoSessionStarted) {
            g_peerJoined = true;
            Log("netplay: GekkoNet session started (the other game is in this fight too)");
        } else if (ev[i]->type == GekkoPlayerDisconnected) {
            g_gkLost = true;
        } else if (ev[i]->type == GekkoDesyncDetected && g_gkDesyncs++ < 5) {
            Log("netplay: GekkoNet reports a desync at frame %d - checksum here %08X, other side %08X",
                ev[i]->data.desynced.frame, ev[i]->data.desynced.local_checksum, ev[i]->data.desynced.remote_checksum);
        }
    }
}

In LocalInputFor(int f) {
    if (g_localSource == 1) {  // no second controller needed: repeat the other player
        int src = f - g_echoFrames;
        return (src >= 0 && src <= g_remoteTop) ? g_remote[src % kRingIn] : In{};
    }
    if (g_localSource == 2 || g_localSource == 3) return ScriptedLocalInput(f);
    return g_localState;
}

void PumpInputs(void* const* inputs, int numInputs);
constexpr int kConfirmedOnlyFrames = 16;  // see NetplayCanAdvance

// NetplayPoll with GekkoNet: frame n is the next one to run. Returns the first
// frame to run again, or -1.
int GkPoll(unsigned n) {
    void* inputs[16];
    PumpInputs(inputs, BattleFrameInputs(inputs, 16));
    g_gkAdvance = g_gkWait = false;
    if (n == (unsigned)kConfirmedOnlyFrames) gekko_set_input_prediction_window(g_gkS, kMaxAhead);
    // Time sync comes first: an update commits us to running the live frame.
    g_lastLocalAdv = gekko_frames_ahead(g_gkS);
    g_remoteAdv = -g_lastLocalAdv;
    if (g_lastLocalAdv >= 1.f && n - g_lastSyncWait >= kSyncEvery) {
        g_lastSyncWait = n;
        ++g_syncWaits;
        ++g_totalSyncWaits;
        g_gkWait = true;
        gekko_network_poll(g_gkS);
        GkSessionEvents();
        return -1;
    }
    if (g_gkInputFor != (int)n) {  // a stalled frame asks again: its input is already in
        g_gkInputFor = (int)n;
        In mine = LocalInputFor((int)n + g_delay);
        gekko_add_local_input(g_gkS, g_gkMe, mine.s);
    }
    int count = 0, redo = -1;
    GekkoGameEvent** ev = gekko_update_session(g_gkS, &count);
    for (int i = 0; i < count; ++i) {
        const GekkoGameEvent& e = *ev[i];
        if (e.type == GekkoLoadEvent) {
            int first = e.data.load.frame + 1;
            if (redo < 0 || first < redo) redo = first;
        } else if (e.type == GekkoAdvanceEvent) {
            int f = e.data.adv.frame;
            memcpy(g_local[f % kRingIn].s, e.data.adv.inputs + g_gkMe * kStateBytes, kStateBytes);
            memcpy(g_remote[f % kRingIn].s, e.data.adv.inputs + (1 - g_gkMe) * kStateBytes, kStateBytes);
            if (f > g_localTop) g_localTop = f;
            if (!e.data.adv.rolling_back) {
                if (f != (int)n) Log("netplay: GekkoNet runs frame %d, the fight is at %u", f, n);
                g_gkAdvance = true;
            }
        } else if (e.type == GekkoSaveEvent) {
            *e.data.save.state_len = 1;
            e.data.save.state[0] = 0;
            *e.data.save.checksum = 0;
            if (e.data.save.frame >= 0) g_gkCk[e.data.save.frame % kCk] = {e.data.save.frame, e.data.save.checksum};
        }
    }
    g_remoteTop = gekko_confirmed_frame(g_gkS);
    GkSessionEvents();
    return redo;
}

}  // namespace

void NetplayInstall(const wchar_t* ini) {
    QueryPerformanceFrequency(&g_freq);
    g_mode = GetPrivateProfileIntW(L"netplay", L"mode", 0, ini);
    g_delay = GetPrivateProfileIntW(L"netplay", L"delay", 2, ini);
    if (g_delay < 0) g_delay = 0;
    if (g_delay > 8) g_delay = 8;
    g_latencyMs = GetPrivateProfileIntW(L"netplay", L"sim_latency_ms", 60, ini);
    g_jitterMs = GetPrivateProfileIntW(L"netplay", L"sim_jitter_ms", 10, ini);
    g_lossPct = GetPrivateProfileIntW(L"netplay", L"sim_loss_percent", 2, ini);
    g_udpSim = GetPrivateProfileIntW(L"netplay", L"udp_sim", 0, ini) != 0;
    g_spikeMs = GetPrivateProfileIntW(L"netplay", L"sim_spike_ms", 0, ini);
    g_spikeEveryS = GetPrivateProfileIntW(L"netplay", L"sim_spike_every_s", 10, ini);
    g_spikeLenMs = GetPrivateProfileIntW(L"netplay", L"sim_spike_length_ms", 500, ini);
    g_spikeRandom = GetPrivateProfileIntW(L"netplay", L"sim_spike_random", 0, ini) != 0;
    g_remoteSource = GetPrivateProfileIntW(L"netplay", L"sim_opponent", 0, ini);
    g_echoFrames = GetPrivateProfileIntW(L"netplay", L"sim_echo_frames", 30, ini);
    g_padCheck = GetPrivateProfileIntW(L"netplay", L"pad_check", 1, ini) != 0;
    g_side = GetPrivateProfileIntW(L"netplay", L"side", 1, ini) == 2 ? 2 : 1;
    g_gk = g_mode == 2 && GetPrivateProfileIntW(L"netplay", L"engine", 0, ini) == 1;
    g_localSource = GetPrivateProfileIntW(L"netplay", L"local_input", 0, ini);
    g_localPort = GetPrivateProfileIntW(L"netplay", L"port", 7000, ini);
    {
        GetModuleFileNameW(nullptr, g_gameDir, MAX_PATH);
        wchar_t* slash = wcsrchr(g_gameDir, L'\\');
        if (slash) slash[1] = 0;
        g_recordReplays = GetPrivateProfileIntW(L"replay", L"record", 1, ini) != 0;
        GetPrivateProfileStringW(L"replay", L"file", L"", g_replayFile, MAX_PATH, ini);
        g_rbTest = GetPrivateProfileIntW(L"replay", L"rollback_test", 0, ini) != 0;
        g_rbEvery = GetPrivateProfileIntW(L"replay", L"rollback_every", 6, ini);
        g_rbLag = GetPrivateProfileIntW(L"replay", L"rollback_lag", 8, ini);
        g_rbSeed = (uint32_t)GetPrivateProfileIntW(L"replay", L"rollback_seed", 1, ini);
        g_fzEvery = GetPrivateProfileIntW(L"replay", L"rollback_freeze_every", 0, ini);
        g_fzMax = GetPrivateProfileIntW(L"replay", L"rollback_freeze_max", 4, ini);
        if (g_fzMax < 1) g_fzMax = 1;
        g_dsEvery = GetPrivateProfileIntW(L"replay", L"disturb_every", 0, ini);
        g_dsMax = GetPrivateProfileIntW(L"replay", L"disturb_max_ms", 40, ini);
        if (g_dsMax < 1) g_dsMax = 1;
        g_dsRng = (uint32_t)GetPrivateProfileIntW(L"replay", L"disturb_seed", 1, ini) * 2654435761u | 1;
        if (g_mode == 3 && g_dsEvery > 0)
            Log("replay: real-time disturbance - a pause of 1..%d ms every ~%d frames", g_dsMax, g_dsEvery);
        if (g_mode == 3 && g_fzEvery > 0) Log("replay: frozen frames - a burst of 1..%d every ~%d frames", g_fzMax, g_fzEvery);
        if (g_rbEvery < 1) g_rbEvery = 1;
        if (g_rbLag < 1) g_rbLag = 1;
        if (g_rbLag > 12) g_rbLag = 12;  // 8 saves every 2nd frame reach 16 frames back
        if (g_mode == 3 && g_rbTest)
            Log("replay: rollback test - a rollback of 1..%d frames every ~%d frames (seed %u); frames are checked once out of reach", g_rbLag, g_rbEvery, g_rbSeed);
        if (g_mode == 3) {
            g_side = 1;  // playback: "local" = P1, "remote" = P2, both from the file
            if (!LoadReplayFile()) Log("replay: nothing to play - fights run with no input");
            Log("netplay: mode 3 - replay playback (both players from the file, no network)");
        } else if (g_mode == 1 || g_mode == 2) {
            Log("replay: netplay fights are %s", g_recordReplays ? "recorded to replays\\" : "not recorded ([replay] record=0)");
        }
        if (g_mode == 2 && (g_localSource == 2 || g_localSource == 3)) {
            uint32_t seed = (uint32_t)GetPrivateProfileIntW(L"netplay", L"input_seed", 1, ini);
            g_holdMax = GetPrivateProfileIntW(L"netplay", L"input_hold_max", 12, ini);
            if (g_holdMax < 1) g_holdMax = 1;
            if (LoadInputSource(seed))
                Log("netplay: P%d's input is %s", g_side,
                    g_localSource == 2 ? "played from the replay file (its own side, looping)"
                                       : "random mashing (states from the replay file)");
            else {
                Log("netplay: local_input=%d needs [replay] file= - using this PC's controller", g_localSource);
                g_localSource = 0;
            }
        }
    }
    {
        wchar_t w[96];
        GetPrivateProfileStringW(L"netplay", L"remote", L"127.0.0.1:7001", w, 96, ini);
        char a[96];
        WideCharToMultiByte(CP_ACP, 0, w, -1, a, sizeof(a), nullptr, nullptr);
        char* colon = strrchr(a, ':');
        if (colon) {
            *colon = 0;
            g_remotePort = atoi(colon + 1);
        }
        lstrcpynA(g_remoteHost, a, sizeof(g_remoteHost));
    }
    if (g_mode != 0) HookGame(kPadRead, &Hook_PadRead, &g_padRead, "RDefaultInput::v12 (device read)");
    if (g_mode != 0)
        HookGame(kDeviceLookup, &Hook_DeviceLookup, &g_deviceLookup, "RDefaultInput::v13 (device lookup)");
    if (g_mode == 1)
        Log("netplay: simulated opponent - delay %d f, one-way latency %d ms + jitter up to %d ms, %d%% loss; P2 %s",
            g_delay, g_latencyMs, g_jitterMs, g_lossPct,
            g_remoteSource == 1 ? "plays from its own controller" : "echoes P1's input");
    if (g_mode == 2) {
        bool ok = UdpOpen();
        Log("netplay: UDP %s - this copy plays P%d (%s), port %d, other side %s:%d, delay %d f", ok ? "ready" : "FAILED",
            g_side,
            g_localSource == 1   ? "echoing the other player's input"
            : g_localSource == 2 ? "inputs from the replay file"
            : g_localSource == 3 ? "random mashing"
                                 : "from this PC's controller",
            g_localPort,
            g_remoteHost, g_remotePort, g_delay);
        Log("netplay: engine %s", g_gk ? "GekkoNet" : "built-in");
        if (g_udpSim)
            Log("netplay: udp_sim on - arriving packets wait %d ms + jitter up to %d ms (round trip ~%d ms with the "
                "other side's), %d%% dropped; spikes %s",
                g_latencyMs, g_jitterMs, 2 * g_latencyMs, g_lossPct,
                g_spikeMs > 0 ? "on" : "off");
        if (g_udpSim && g_spikeMs > 0)
            Log("netplay: spikes - +%d ms for %d ms every %d s%s", g_spikeMs, g_spikeLenMs, g_spikeEveryS,
                g_spikeRandom ? " on average, each different" : "");
    }
}

// Both games must start a fight from the same random state: the fight's two
// generators (global RRandomXor32 objects in .data, xorshift128 state at
// +4..+0x10) are set to fixed values when a new battle mode first updates.
static const uint32_t kSeeds[2][4] = {{0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A},
                                      {0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19}};
static const uint32_t kRngRvas[2] = {0x5E2428, 0x5E243C};

static void Seed() {
    for (int i = 0; i < 2; ++i) memcpy(static_cast<uint8_t*>(GameRva(kRngRvas[i])) + 4, kSeeds[i], 16);
}

void NetplayOnNewBattle() {
    if (g_mode == 0) return;
    uint32_t before[2][4];
    for (int i = 0; i < 2; ++i) memcpy(before[i], static_cast<uint8_t*>(GameRva(kRngRvas[i])) + 4, 16);
    Seed();
    Log("netplay: new battle - fight random generators were %08X %08X %08X %08X / %08X %08X %08X %08X, set to the "
        "netplay seed",
        before[0][0], before[0][1], before[0][2], before[0][3], before[1][0], before[1][1], before[1][2], before[1][3]);
}

// Render thread, every presented frame: outside fights the fight generators
// are held at the fixed seed, so the battle is built (character select ->
// loading) from the same random state in both games. (Seeding only at the
// battle's first update left everything randomized while it was being
// created different between the two games: desync from frame 15.)
void NetplayOnFrame() {
    if (g_mode == 0 || g_session) return;
    Seed();  // also modes 1 and 3: a recording and its playback must build the battle from the same state
    if (g_mode != 2) return;
    if (g_gk) {  // after a fight: GekkoNet resends our last inputs for a while
        if (!g_gkS) return;
        if (g_lingerUntil && (int)(GetTickCount() - g_lingerUntil) < 0) {
            gekko_network_poll(g_gkS);
        } else {
            g_lingerUntil = 0;
            GkClose();
        }
        return;
    }
    // After a fight: resend our last inputs until the other side has them all.
    if (g_lingerUntil && (int)(GetTickCount() - g_lingerUntil) < 0) {
        uint8_t pkt[kMaxPacket];
        int len;
        while ((len = Recv(pkt)) > 0) {
            if (pkt[0] == kPktInput && len >= 10) {
                int ack;
                memcpy(&ack, pkt + 6, 4);
                if (ack > g_peerAck) g_peerAck = ack;
            } else if (pkt[0] == kPktPing && len >= 9) {
                pkt[0] = kPktPong;
                Send(pkt, 9);
            }
        }
        if (g_peerAck >= g_localTop) {
            Log("netplay: the other game has all our inputs of the finished fight");
            g_lingerUntil = 0;
            return;
        }
        len = WriteInputs(pkt, g_local, g_peerAck + 1, g_localTop, g_remoteTop);
        Send(pkt, len);
    } else if (g_lingerUntil) {
        Log("netplay: stopped resending the finished fight's inputs (the other game confirmed up to frame %d of %d)",
            g_peerAck, g_localTop);
        g_lingerUntil = 0;
    }
}

void NetplayNoteChecksum(unsigned frame, uint32_t value, uint32_t charHash) {
    if (!g_session) return;
    Ck& c = CkFor((int)frame);
    if (c.mineFinal) return;  // already sent; a re-run past that point would be a bug
    c.mine = value;
    if (g_gk && g_gkCk[frame % kCk].frame == (int)frame) *g_gkCk[frame % kCk].value = value;
    c.chMine = charHash;
    c.haveMine = true;
}

bool NetplayEnabled() { return g_mode != 0; }
bool NetplaySessionActive() { return g_session; }
bool NetplayPeerJoined() { return g_peerJoined; }
bool NetplayLost() { return g_session && g_gk && g_gkLost; }
void* NetplayLocalInput() { return g_localIn; }
void* NetplayRemoteInput() { return g_remoteIn; }
float NetplayPingMs() { return g_ping; }
int NetplayDelay() { return g_delay; }

bool NetplayBeginFight() {
    g_lingerUntil = 0;  // a new fight: stop resending the previous one
    void *p1, *p2;
    int s1, s2;
    ResolvePlayers(&p1, &p2, &s1, &s2);
    if (!p1 || !p2 || p1 == p2) {
        Log("netplay: can't run in this fight - P1/P2 inputs %p / %p (slots %d / %d). Start a 2-player versus with "
            "two controllers (P2 can be the keyboard).",
            p1, p2, s1, s2);
        return false;
    }
    if (g_side == 2) {  // this copy plays P2: "local" is P2's input object
        void* t = p1;
        p1 = p2;
        p2 = t;
        int ts = s1;
        s1 = s2;
        s2 = ts;
    }
    ++g_fightId;
    g_peerJoined = false;
    g_mainTid = GetCurrentThreadId();
    memset(g_ck, 0, sizeof(g_ck));
    for (Ck& c : g_ck) c.frame = -1;
    g_ckMatched = g_ckDesyncs = 0;
    g_repNext = 0;  // replay: a fresh recording (modes 1, 2) / playback from frame 0 (mode 3)
    if (g_mode != 3) g_repN = 0;
    g_repDiverged = -1;
    g_repMatched = 0;
    g_repEndLogged = g_repClassChecked = false;
    g_lastLatched = -1;
    g_recClasses[0] = g_recClasses[1] = 0;
    g_rbRng = g_rbSeed ? g_rbSeed : 1;  // rollback test: the same schedule every playback
    g_rbForced = 0;
    g_fzRng = (g_rbSeed ? g_rbSeed : 1) * 2654435761u | 1;
    g_fzLeft = 0;
    g_fzFrames = 0;
    g_firstDesync = -1;
    g_haveRemoteAdv = false;
    g_remoteAdv = g_lastLocalAdv = 0;
    g_lastSyncWait = g_syncWaits = g_totalSyncWaits = 0;
    AcquireSRWLockExclusive(&g_trueLock);
    memcpy(g_trueLocal, static_cast<uint8_t*>(p1) + kCurStateOffset, kStateBytes);
    memcpy(g_trueRemote, static_cast<uint8_t*>(p2) + kCurStateOffset, kStateBytes);
    ReleaseSRWLockExclusive(&g_trueLock);
    g_localIn = p1;
    g_remoteIn = p2;
    g_localQ = QueueOf(p1);
    g_remoteQ = QueueOf(p2);
    memset(g_local, 0, sizeof(g_local));
    memset(g_remote, 0, sizeof(g_remote));
    memset(g_used, 0, sizeof(g_used));
    memset(p_local, 0, sizeof(p_local));
    memset(p_remote, 0, sizeof(p_remote));
    memset(g_link, 0, sizeof(g_link));
    // Frames before the delay has passed have neutral input on both sides.
    g_localTop = g_remoteTop = g_delay - 1;
    p_localTop = p_remoteTop = g_delay - 1;
    g_usedTop = -1;
    g_peerAck = p_ackFromUs = g_delay - 1;
    p_frame = 0;
    g_localState = g_p2State = In{};
    g_loggedStates = 0;
    g_latch = -1;
    g_ping = -1;
    if (g_gk) {
        g_localTop = g_remoteTop = -1;
        if (!GkOpen()) {
            Log("netplay: GekkoNet session could not be created - no netplay in this fight");
            GkClose();
            g_localIn = g_remoteIn = g_localQ = g_remoteQ = nullptr;
            return false;
        }
    }
    g_session = true;
    g_totalRollbacks = g_totalStalls = g_totalFrames = 0;
    g_liveFrames = g_rollbacks = g_resimFrames = g_maxDepth = g_stalls = 0;
    g_rollbackMs = g_rollbackMaxMs = 0;
    g_sent = g_lost = 0;
    Log("netplay: fight %u started - local P%d input %p (slot %d), remote P%d input %p (slot %d)", g_fightId, g_side, p1,
        s1, 3 - g_side, p2, s2);
    if (g_mode == 2 && g_localSource == 3) {
        ReseedInputs();
        Log("netplay: random input for fight %u of this session (seed %u)", g_inFight + 1, g_inSeed);
        ++g_inFight;
    }
    return true;
}

void NetplayEndFight(const char* why) {
    if (!g_session) return;
    LogStats("last stretch");
    Log("netplay: fight over (%s) - %u frames, %u rollbacks, %u stalls", why, g_totalFrames, g_totalRollbacks,
        g_totalStalls);
    if (g_mode == 2)
        Log("netplay: sync check - %u checksums matched, %u DESYNCS%s", g_ckMatched, g_ckDesyncs,
            g_ckDesyncs ? " (see the first DESYNC line above)" : "");
    if (g_mode == 3) {
        if (g_repDiverged >= 0)
            Log("replay: playback ended at frame %d - DIVERGED from the recording at frame %d", g_lastLatched, g_repDiverged);
        else
            Log("replay: playback ended at frame %d - all %d checked frames matched the recording", g_lastLatched, g_repMatched);
        if (g_rbTest || g_fzEvery > 0 || g_dsEvery > 0)
            Log("replay: test - %u scripted rollbacks, %u scripted frozen frames, %u pauses (%u ms in all)", g_rbForced,
                g_fzFrames, g_dsCount, g_dsMs);
    } else {
        RecordUpTo(g_lastLatched);  // the frames not final yet: as the fight last ran them
        WriteReplayFile();
    }
    g_session = false;
    g_localIn = g_remoteIn = g_localQ = g_remoteQ = nullptr;
    // The other game may still be a few frames short of the end and need our
    // last inputs - if their packets were lost, it waited forever (two-game
    // test, fight 4). Keep resending them for a while (NetplayOnFrame).
    if (g_mode == 2) g_lingerUntil = GetTickCount() + 4000;
}

int NetplayPoll(unsigned nextFrame) {
    if (!g_session) return -1;
    if (g_mode == 3) return ScriptedRollback(nextFrame);  // playback: none, or a scripted one (rollback test)
    if (g_gk) return GkPoll(nextFrame);
    if (g_mode == 1) PeerStep();
    int mismatch = -1;
    uint8_t pkt[kMaxPacket];
    int len;
    while ((len = Recv(pkt)) > 0) {
        g_peerJoined = true;  // Recv drops other fights' packets
        if (HandleOwnPacket(pkt, len)) continue;
        if (pkt[0] == kPktInput) {
            int before = g_remoteTop;
            int first = ReadInputs(pkt, len, g_remote, &g_remoteTop, &g_peerAck);
            if (first < 0) continue;
            for (int f = before + 1; f <= g_remoteTop; ++f) {
                if (f <= g_usedTop && f < (int)nextFrame && !Same(g_used[f % kRingIn], g_remote[f % kRingIn])) {
                    if (mismatch < 0 || f < mismatch) mismatch = f;
                }
            }
        }
    }
    return mismatch;
}

bool NetplayShouldWait(unsigned frame) {
    if (g_session && g_mode == 3) {  // playback: scripted delays and frozen frames (tests)
        ScriptedDelay(frame);
        return ScriptedFreeze(frame);
    }
    if (g_session && g_gk) return g_gkWait;
    if (!g_session || g_mode != 2 || !g_haveRemoteAdv) return false;
    float diff = (LocalAdvantage(frame) - g_remoteAdv) / 2.f;
    // Ahead of the other side: stretch this frame by 2 ms instead of freezing
    // a whole one. A freeze still ran the rest of the frame update (camera and
    // the like) on one side only - a desync (two-game test, frame 899).
    // Stretching frame time can't work: the game runs a fixed 60 updates a
    // second and makes up late presents with extra updates on its own. So the
    // side ahead skips whole game frames (a freeze: no game update at all, the
    // screen is redrawn), at most one per kSyncEvery frames.
    g_stretching = false;
    if (diff < 1.f || frame - g_lastSyncWait < kSyncEvery) return false;
    g_lastSyncWait = frame;
    ++g_syncWaits;
    ++g_totalSyncWaits;
    return true;
}

bool NetplayTimeSyncSlowing() { return g_session && g_stretching; }

// The first frames of a fight never run on a predicted input: at frame 9 the
// game creates its worker threads suspended (0x29D401) and starts them later;
// a rollback across that frame created them again and left the first set
// suspended for good - one game then hung in the fight teardown waiting for
// them (two-game test). Nothing the players do matters this early.
bool NetplayCanAdvance(unsigned frame) {
    if (!g_session || g_mode == 3) return true;
    if (g_gk) return g_gkAdvance || g_gkWait;
    if ((int)frame < kConfirmedOnlyFrames) return (int)frame <= g_remoteTop;
    return (int)frame <= g_remoteTop + kMaxAhead;
}

void NetplayPumpInputs(void* const* inputs, int numInputs) {
    if (g_session && !g_gk) PumpInputs(inputs, numInputs);  // GekkoNet: GkPoll did, this frame's input had to be ready
}

namespace {
void PumpInputs(void* const* inputs, int numInputs) {
    // Empty every input queue (the game no longer pops them in netplay
    // fights); keep the local player's and P2's device state.
    void* done[16];
    int nDone = 0;
    auto drain = [&](void* in) {
        if (!in) return;
        for (int i = 0; i < nDone; ++i) {
            if (done[i] == in) return;
        }
        if (nDone < 16) done[nDone++] = in;
        // Take every queued event: the queue holds 5 and the input thread drops
        // events while it is full, which slow frames (rollbacks) caused when
        // only one event was taken per frame - presses and releases went
        // missing. The newest state wins; a button pressed and released in
        // between still shows as pressed for this frame.
        uint8_t st[kStateBytes], next[kStateBytes];
        AcquireSRWLockExclusive(&g_trueLock);  // input thread: no read of the true state mid-update
        bool any = DeterminismRealPop(QueueOf(in), st);
        uint32_t seen = 0;
        int popped = any ? 1 : 0;
        while (any && popped < 16 && DeterminismRealPop(QueueOf(in), next)) {
            uint32_t b;
            memcpy(&b, st, 4);
            seen |= b;
            memcpy(st, next, kStateBytes);
            ++popped;
        }
        if (any) {
            if (in == g_localIn) memcpy(g_trueLocal, st, kStateBytes);
            if (in == g_remoteIn) memcpy(g_trueRemote, st, kStateBytes);
        }
        ReleaseSRWLockExclusive(&g_trueLock);
        if (!any) return;
        if (popped > 1) ++g_multiPops;
        In c = Canonical(st);
        {
            const In& before = in == g_localIn ? g_localState : g_p2State;
            uint32_t last, prev;
            memcpy(&last, c.s, 4);
            memcpy(&prev, before.s, 4);
            uint32_t taps = seen & ~last & ~prev;
            if (taps) {
                last |= taps;
                memcpy(c.s, &last, 4);
                ++g_taps;
            }
        }
        // Layout aid: the first state changes of every input object, raw.
        {
            static void* s_obj[8];
            static In s_last[8];
            static int s_count[8];
            int k = 0;
            while (k < 8 && s_obj[k] && s_obj[k] != in) ++k;
            if (k < 8) {
                if (!s_obj[k]) s_obj[k] = in;
                In raw;
                memcpy(raw.s, st, kStateBytes);
                if (!Same(raw, s_last[k]) && s_count[k] < 25) {
                    ++s_count[k];
                    s_last[k] = raw;
                    char line[200] = "";
                    for (int o = 0; o < kStateBytes; o += 4) {
                        uint32_t v;
                        memcpy(&v, st + o, 4);
                        wsprintfA(line + lstrlenA(line), "%08X ", v);
                    }
                    Log("netplay: input %p%s state %s", in,
                        in == g_localIn ? " (P1)" : in == g_remoteIn ? " (P2)" : "", line);
                }
            }
        }
        if (in == g_localIn) {
            g_localState = c;
        } else if (in == g_remoteIn) {
            g_p2State = c;
        }
    };
    drain(g_localIn);
    drain(g_remoteIn);
    for (int i = 0; i < numInputs; ++i) drain(inputs[i]);
}
}  // namespace

// ---- pad check (debug): the controller read directly vs what the mod got ----------------
// Logs every change of the XInput d-pad/buttons and of the local state the mod
// received, with frame numbers, so missed or stuck inputs show up as a change
// on one side without a matching change on the other.
struct XPad {
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
};
struct XPadState {
    DWORD packet;
    XPad pad;
};
using XGetFn = DWORD(WINAPI*)(DWORD, XPadState*);
XGetFn g_xget = nullptr;
bool g_xtried = false;
WORD g_xprev = 0xFFFF;
uint32_t g_modPrev = 0xFFFFFFFF;
unsigned g_xChangeFrame = 0;
int g_padLogs = 0;

void PadCheck(unsigned frame) {
    if (!g_padCheck) return;
    if (frame == 0) {  // new fight
        g_padLogs = 0;
        g_xprev = 0xFFFF;
        g_modPrev = 0xFFFFFFFF;
    }
    if (!g_xtried) {
        g_xtried = true;
        const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
        for (const wchar_t* d : dlls) {
            if (HMODULE m = LoadLibraryW(d)) {
                g_xget = reinterpret_cast<XGetFn>(GetProcAddress(m, "XInputGetState"));
                if (g_xget) break;
            }
        }
        if (!g_xget) Log("pad check: XInput not available");
    }
    if (!g_xget || g_padLogs >= 400) return;
    WORD x = 0;
    for (DWORD i = 0; i < 4; ++i) {
        XPadState s = {};
        if (g_xget(i, &s) == ERROR_SUCCESS) x |= s.pad.buttons;
    }
    uint32_t mod;
    memcpy(&mod, g_localState.s, 4);
    if (x != g_xprev) {
        static const char* const kDir[16] = {"-", "U", "D", "UD", "L", "UL", "DL", "UDL",
                                             "R", "UR", "DR", "UDR", "LR", "ULR", "DLR", "UDLR"};
        Log("pad check: frame %u  XInput d-pad %-4s buttons %04X", frame, kDir[x & 0xF], x & 0xFFF0);
        ++g_padLogs;
        g_xprev = x;
        g_xChangeFrame = frame;
    }
    if (mod != g_modPrev) {
        Log("pad check: frame %u    mod got %08X  (%u frames after the last XInput change)", frame, mod,
            frame - g_xChangeFrame);
        ++g_padLogs;
        g_modPrev = mod;
    }
}

void NetplayAdvanceLocal(unsigned frame, void* const* inputs, int numInputs) {
    if (!g_session) return;
    if (g_mode == 3) {  // replay playback: nothing to send, check the previous frame against the recording
        NetplayPumpInputs(inputs, numInputs);
        ReplayCheck(frame);
        ++g_liveFrames;
        ++g_totalFrames;
        if (g_liveFrames >= 600) LogStats("last 10 s");
        return;
    }
    NetplayPumpInputs(inputs, numInputs);
    PadCheck(frame);
    uint8_t pkt[kMaxPacket];
    if (!g_gk) {
        int f = (int)frame + g_delay;
        g_local[f % kRingIn] = g_mode == 2 ? LocalInputFor(f) : g_localState;
        if (f > g_localTop) g_localTop = f;
        int len = WriteInputs(pkt, g_local, g_peerAck + 1, g_localTop, g_remoteTop);
        Send(pkt, len);
    }
    if (frame % 10 == 0) {
        pkt[0] = kPktPing;
        double t0 = NowMs();
        memcpy(pkt + 1, &t0, 8);
        Send(pkt, 9);
        if (g_mode == 2 && !g_gk) {
            g_lastLocalAdv = LocalAdvantage(frame);
            int v = (int)(g_lastLocalAdv * 100.f);
            pkt[0] = kPktTimeSync;
            memcpy(pkt + 1, &v, 4);
            Send(pkt, 5);
        }
    }
    // A checksummed frame that is now final (remote input confirmed, beyond
    // rollback reach): send ours, compare with theirs if it is here.
    int ckf = (int)frame - kCkLag;
    if (ckf >= 0 && ckf % kCkEvery == 0 && ckf <= g_remoteTop) {
        Ck& c = CkFor(ckf);
        if (c.haveMine && !c.mineFinal) {
            c.mineFinal = true;
            c.inMine = FedHash(ckf);
            pkt[0] = kPktChecksum;
            memcpy(pkt + 1, &ckf, 4);
            memcpy(pkt + 5, &c.mine, 4);
            memcpy(pkt + 9, &c.inMine, 4);
            memcpy(pkt + 13, &c.chMine, 4);
            Send(pkt, 17);
            CkCompare(c);
        }
        RecordUpTo(ckf);  // the frame is final: into the replay
    }
    ++g_liveFrames;
    ++g_totalFrames;
    if (g_liveFrames >= 600) LogStats("last 10 s");
}


void NetplaySetLatchFrame(int frame) {
    g_latch = frame;
    if (frame > g_lastLatched) g_lastLatched = frame;
}

bool NetplayPop(void* queue, void* out, bool* ret) {
    if (!g_session) return false;
    if (g_latch < 0) {
        // Another reader of the players' queues outside our latch (one runs
        // every frame) would take device events before NetplayPumpInputs
        // sees them: missed presses, lost releases. It gets "no event".
        if (queue == g_localQ || queue == g_remoteQ) {
            ++g_blockedPops;
            *ret = false;
            return true;
        }
        return false;
    }
    In in;
    if (g_mode == 3) {  // replay playback: both players from the file
        if (queue != g_localQ && queue != g_remoteQ) {
            *ret = false;
            return true;
        }
        if (g_latch < g_repN) {
            in = queue == g_localQ ? g_rep[g_latch].p1 : g_rep[g_latch].p2;
        } else {
            in = In{};
            if (!g_repEndLogged) {
                g_repEndLogged = true;
                Log("replay: end of the recording at frame %d - both players get no input from here", g_latch);
            }
        }
    } else if (queue == g_localQ) {
        in = g_latch <= g_localTop ? g_local[g_latch % kRingIn] : g_localState;
    } else if (queue == g_remoteQ) {
        in = g_gk ? g_remote[g_latch % kRingIn] : Predict(g_latch);  // GekkoNet: as it asked to run the frame
        g_used[g_latch % kRingIn] = in;
        if (g_latch > g_usedTop) g_usedTop = g_latch;
    } else {
        *ret = false;  // other devices: no new event (state held)
        return true;
    }
    memcpy(out, in.s, kStateBytes);
    {
        bool isP1 = (queue == g_localQ) == (g_side == 1);
        g_fedFrame[g_latch % kCk] = g_latch;
        memcpy(isP1 ? g_fedP1[g_latch % kCk] : g_fedP2[g_latch % kCk], in.s, kStateBytes);
    }
    *ret = true;
    return true;
}

void NetplayNoteRollback(int frames, double ms) {
    ++g_rollbacks;
    ++g_totalRollbacks;
    g_resimFrames += frames;
    if ((unsigned)frames > g_maxDepth) g_maxDepth = frames;
    g_rollbackMs += ms;
    if (ms > g_rollbackMaxMs) g_rollbackMaxMs = ms;
}

void NetplayNoteSave(bool saved, double ms) {
    if (saved) {
        ++g_saves;
        g_saveMs += ms;
    }
}

void NetplayNoteFrameWork(double ms) {
    ++g_workFrames;
    g_workMs += ms;
    if (ms > g_workMaxMs) g_workMaxMs = ms;
    if (ms > 16.7) ++g_workOverBudget;
}

// Playback: every frame is final (no saves) - except in the rollback test,
// where the last rollback_lag frames count as unconfirmed.
int NetplayConfirmedFrame() {
    if (g_mode != 3) return g_remoteTop;
    return g_rbTest ? g_lastLatched - g_rbLag : 0x3FFFFFFF;
}

void NetplayNoteCatchUp() { ++g_catchUps; }

void NetplayNoteStall() {
    ++g_stalls;
    ++g_totalStalls;
}

}  // namespace mod
