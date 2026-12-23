/*
 * dplay8.cpp - DirectPlay 8 for a lifted game: IDirectPlay8Client, IDirectPlay8Server and
 * IDirectPlay8Address, the classes a game makes with CoCreateInstance from dpnet.dll, on
 * DPNet (this folder), which speaks Microsoft's DirectPlay 8 protocol over UDP. A game on a
 * host without DirectPlay hosts sessions that machines running Microsoft's dpnet.dll join,
 * and joins theirs.
 *
 * Client/server sessions only, DPNet's scope: IDirectPlay8Peer, groups, host migration, lobby
 * launching and voice are not here. CoCreateInstance(CLSID_DirectPlay8Peer) fails and says so.
 *
 * Threads. A client or server object has, from Initialize to Close, a network thread that alone
 * runs its DPNet objects and its sockets: it feeds received datagrams in, ticks the protocol
 * every 10 ms, and calls the game's message handler from inside DPNet's events, as DirectPlay
 * calls it from threads of its own. The game's calls do not wait for that thread: what changes
 * the session is queued for it, and what reads the session (players, names, addresses,
 * statistics, the application description) reads tables it keeps under a lock that is never
 * held while game code runs or while anyone waits for the machine. So a handler that takes a
 * game lock, which the main thread holds while it calls SendTo, waits for nothing that waits
 * for it. Close and the _SYNC flags do wait, with the machine given up.
 *
 * Two calls run on the caller's thread, as DirectPlay runs them: Host creates the server's own
 * player (DPN_MSGID_CREATE_PLAYER) before it returns, and a server sending to itself (its own
 * DPNID, or all players without DPNSEND_NOLOOPBACK) gets the message back as DPN_MSGID_RECEIVE,
 * from the network thread.
 *
 * Sockets. A server binds its port on every interface, the device address's port or else the
 * first free one of 2302-2400, as DirectPlay's TCP/IP service provider does. Unless the session
 * says DPNSESSION_NODPNSVR it binds DPNSVR's 6073 too: a Windows client enumerating a host
 * without a port sends its query there, and the answer goes out from the game port, as DPNSVR's
 * forwarding has the game answer. A client binds the first free port of 2302-2400 and sends its
 * queries to the host's port, to 6073 and 2302 when the address names no port, or with no host
 * to every interface's broadcast address and to this machine, on all of 2302-2400 here.
 *
 * HLE_DPLOG=1 logs every call; otherwise each method logs its first.
 */
#define _DARWIN_C_SOURCE 1
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

extern "C" {
#include "win32hle.h"
}
#include "dpnet_session.h"

using namespace DPNet;

namespace
{
// ---------------------------------------------------------------- dplay8.h, dpaddr.h
constexpr uint32_t DPN_OK = 0;
constexpr uint32_t DPNSUCCESS_EQUAL = 0x00158005u;
constexpr uint32_t DPNSUCCESS_NOTEQUAL = 0x0015800Au;
constexpr uint32_t DPNSUCCESS_PENDING = 0x0015800Eu;
constexpr uint32_t E_NOTIMPL_ = 0x80004001u;
constexpr uint32_t E_NOINTERFACE_ = 0x80004002u;
constexpr uint32_t E_POINTER_ = 0x80004003u;
constexpr uint32_t E_FAIL_ = 0x80004005u;
constexpr uint32_t E_INVALIDARG_ = 0x80070057u;
constexpr uint32_t REGDB_E_CLASSNOTREG_ = 0x80040154u;
constexpr uint32_t dpnerr(uint32_t Code) { return 0x80158000u + Code; }
constexpr uint32_t DPNERR_ALREADYCONNECTED = dpnerr(0x060);
constexpr uint32_t DPNERR_ALREADYINITIALIZED = dpnerr(0x080);
constexpr uint32_t DPNERR_BUFFERTOOSMALL = dpnerr(0x100);
constexpr uint32_t DPNERR_CONNECTING = dpnerr(0x150);
constexpr uint32_t DPNERR_CONNECTIONLOST = dpnerr(0x160);
constexpr uint32_t DPNERR_DOESNOTEXIST = dpnerr(0x180);
constexpr uint32_t DPNERR_HOSTTERMINATEDSESSION = dpnerr(0x270);
constexpr uint32_t DPNERR_INVALIDADDRESSFORMAT = dpnerr(0x290);
constexpr uint32_t DPNERR_INVALIDDEVICEADDRESS = dpnerr(0x320);
constexpr uint32_t DPNERR_INVALIDHANDLE = dpnerr(0x360);
constexpr uint32_t DPNERR_INVALIDHOSTADDRESS = dpnerr(0x370);
constexpr uint32_t DPNERR_INVALIDPLAYER = dpnerr(0x420);
constexpr uint32_t DPNERR_NOCONNECTION = dpnerr(0x480);
constexpr uint32_t DPNERR_UNINITIALIZED = dpnerr(0x640);
constexpr uint32_t DPNERR_USERCANCEL = dpnerr(0x650);
constexpr uint32_t DPNERR_UNSUPPORTED = E_NOTIMPL_;

constexpr uint32_t MSG_ASYNC_OP_COMPLETE = 0xFFFF0003u;
constexpr uint32_t MSG_CONNECT_COMPLETE = 0xFFFF0005u;
constexpr uint32_t MSG_CREATE_PLAYER = 0xFFFF0007u;
constexpr uint32_t MSG_DESTROY_PLAYER = 0xFFFF0009u;
constexpr uint32_t MSG_ENUM_HOSTS_QUERY = 0xFFFF000Au;
constexpr uint32_t MSG_ENUM_HOSTS_RESPONSE = 0xFFFF000Bu;
constexpr uint32_t MSG_INDICATE_CONNECT = 0xFFFF000Eu;
constexpr uint32_t MSG_INDICATED_CONNECT_ABORTED = 0xFFFF000Fu;
constexpr uint32_t MSG_RECEIVE = 0xFFFF0011u;
constexpr uint32_t MSG_RETURN_BUFFER = 0xFFFF0013u;
constexpr uint32_t MSG_SEND_COMPLETE = 0xFFFF0014u;
constexpr uint32_t MSG_TERMINATE_SESSION = 0xFFFF0016u;

constexpr uint32_t OP_SYNC = 0x80000000u;   // DPNSEND_SYNC, DPNCONNECT_SYNC, DPNENUMHOSTS_SYNC, DPNSET*INFO_SYNC
constexpr uint32_t ENUMHOSTS_NOBROADCASTFALLBACK = 0x0002;
constexpr uint32_t SEND_NOCOPY = 0x0001, SEND_NOCOMPLETE = 0x0002, SEND_NOLOOPBACK = 0x0020;
constexpr uint32_t CANCEL_CONNECT = 0x0001, CANCEL_ENUM = 0x0002, CANCEL_ALL = 0x8000;
constexpr uint32_t INFO_NAME = 0x0001, INFO_DATA = 0x0002;
constexpr uint32_t PLAYER_LOCAL = 0x0002, PLAYER_HOST = 0x0004;
constexpr uint32_t ENUM_PLAYERS = 0x0001;
constexpr uint32_t INFINITE_ = 0xFFFFFFFFu;
constexpr uint32_t DT_STRING = 1, DT_DWORD = 2, DT_GUID = 3, DT_BINARY = 4, DT_STRING_ANSI = 5;
constexpr uint32_t kMaxEnumResponse = 983;   // DPN_SP_CAPS.dwMaxEnumPayloadSize of the TCP/IP provider
constexpr uint16_t kDpnsvrPort = 6073, kFirstPort = 2302, kLastPort = 2400;

const FGuid IID_IUnknown_{0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const FGuid CLSID_Client{0x743F1DC6, 0x5ABA, 0x429F, {0x8B, 0xDF, 0xC5, 0x4D, 0x03, 0x25, 0x3D, 0xC2}};
const FGuid CLSID_Server{0xDA825E1B, 0x6830, 0x43D7, {0x83, 0x5D, 0x0B, 0x5A, 0xD8, 0x29, 0x56, 0xA2}};
const FGuid CLSID_Peer{0x286F484D, 0x375E, 0x4458, {0xA2, 0x72, 0xB1, 0x38, 0xE2, 0xF8, 0x0A, 0x6A}};
const FGuid CLSID_Address{0x934A9523, 0xA3CA, 0x4BC5, {0xAD, 0xA0, 0xD6, 0xD9, 0x5D, 0x97, 0x94, 0x21}};
const FGuid IID_Client{0x5102DACD, 0x241B, 0x11D3, {0xAE, 0xA7, 0x00, 0x60, 0x97, 0xB0, 0x14, 0x11}};
const FGuid IID_Server{0x5102DACE, 0x241B, 0x11D3, {0xAE, 0xA7, 0x00, 0x60, 0x97, 0xB0, 0x14, 0x11}};
const FGuid IID_Address{0x83783300, 0x4063, 0x4C8A, {0x9D, 0xB3, 0x82, 0x83, 0x0A, 0x7F, 0xEB, 0x31}};
const FGuid SP_TCPIP{0xEBFE7BA0, 0x628D, 0x11D2, {0xAE, 0x0F, 0x00, 0x60, 0x97, 0xB0, 0x14, 0x11}};
// The one adapter EnumServiceProviders lists for TCP/IP: all of them, as one.
const FGuid kAllAdapters{0x4CE725F6, 0xD3C0, 0xDADE, {0xBA, 0x6F, 0x11, 0xF9, 0x65, 0xBC, 0x42, 0x99}};
static_assert(sizeof(FGuid) == 16, "FGuid is a GUID's 16 bytes");

// ---------------------------------------------------------------- log, time, handles
bool Verbose()
{
    static const bool V = [] {
        const char* E = getenv("HLE_DPLOG");
        return E && *E && *E != '0';
    }();
    return V;
}
std::mutex g_LogMu;
std::set<std::string> g_Said;
void Trace(const char* Method)
{
    std::lock_guard<std::mutex> L(g_LogMu);
    if (Verbose() || g_Said.insert(Method).second)
        fprintf(stderr, "[dplay8] %s\n", Method);
}
#define LOG(...) fprintf(stderr, "[dplay8] " __VA_ARGS__)

// HLE_DPLOG=1: bytes in hex, 16 to a line, to compare what this DirectPlay and Microsoft's
// exchange (a game's join data and replies, packets the network thread can't read).
void Dump(const char* What, const uint8_t* P, size_t N)
{
    if (!Verbose())
        return;
    std::lock_guard<std::mutex> L(g_LogMu);
    fprintf(stderr, "[dplay8] %s (%zu bytes)\n", What, N);
    const size_t Max = N < 4096 ? N : 4096;
    for (size_t i = 0; i < Max; i += 16)
    {
        char Hex[16 * 3 + 1] = {}, Txt[17] = {};
        for (size_t j = 0; j < 16; ++j)
        {
            if (i + j < Max)
            {
                snprintf(Hex + j * 3, 4, "%02x ", P[i + j]);
                Txt[j] = P[i + j] >= 0x20 && P[i + j] < 0x7F ? (char)P[i + j] : '.';
            }
            else
            {
                memcpy(Hex + j * 3, "   ", 3);
                Txt[j] = ' ';
            }
        }
        fprintf(stderr, "[dplay8]   %04zx  %s %s\n", i, Hex, Txt);
    }
    if (Max < N)
        fprintf(stderr, "[dplay8]   ... and %zu more bytes\n", N - Max);
}

uint32_t NowMs()
{
    return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
std::atomic<uint32_t> g_NextHandle{0x00100000u};
uint32_t NewHandle()
{
    uint32_t H;
    do
        H = ++g_NextHandle;
    while (!H);
    return H;
}

// ---------------------------------------------------------------- guest memory
// Guest memory is touched under the machine: in a method (the game's call), or on a network
// thread inside a Machine scope.
struct Machine
{
    Machine() { mach_enter(); }
    ~Machine() { mach_leave(); }
    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;
};
inline uint8_t* Gp(uint32_t Va) { return (uint8_t*)hle_ptr(Va); }
inline uint32_t R32(uint32_t Va) { return MEM32(Va); }
inline void W32(uint32_t Va, uint32_t V) { MEM32(Va) = V; }
FGuid RGuid(uint32_t Va)
{
    FGuid G;
    if (Va)
        memcpy(&G, Gp(Va), 16);
    return G;
}
void WGuid(uint32_t Va, const FGuid& G) { memcpy(Gp(Va), &G, 16); }
std::u16string RWStr(uint32_t Va)
{
    std::u16string S;
    if (!Va)
        return S;
    for (uint32_t I = 0; I < 65536; I++)
    {
        uint16_t C;
        memcpy(&C, Gp(Va + 2 * I), 2);
        if (!C)
            break;
        S.push_back((char16_t)C);
    }
    return S;
}
std::string RAStr(uint32_t Va)
{
    std::string S;
    if (Va)
        for (uint32_t I = 0; I < 65536 && Gp(Va)[I]; I++)
            S.push_back((char)Gp(Va)[I]);
    return S;
}
FBytes RBytes(uint32_t Va, uint32_t N)
{
    FBytes B;
    if (Va && N)
        B.assign(Gp(Va), Gp(Va) + N);
    return B;
}
uint32_t GAlloc(uint32_t N) { return hle_va(hle_alloc(N ? N : 1)); }   // zeroed
uint32_t GCopy(const void* P, size_t N)
{
    if (!N)
        return 0;
    const uint32_t Va = GAlloc((uint32_t)N);
    memcpy(Gp(Va), P, N);
    return Va;
}
void GFree(uint32_t Va)
{
    if (Va)
        hle_free(hle_ptr(Va));
}
std::u16string Widen(const std::string& S)
{
    std::u16string W;
    for (unsigned char C : S)
        W.push_back(C);
    return W;
}
std::string Narrow(const std::u16string& W)
{
    std::string S;
    for (char16_t C : W)
        S.push_back(C < 0x80 ? (char)C : '?');
    return S;
}
// The DPN_BUFFER_DESC array a send names, as one message.
FBytes Gather(uint32_t Arr, uint32_t Count)
{
    FBytes B;
    for (uint32_t I = 0; Arr && I < Count && I < 256; I++)
    {
        const uint32_t Size = R32(Arr + 8 * I), Data = R32(Arr + 8 * I + 4);
        if (Size && Data)
            B.insert(B.end(), Gp(Data), Gp(Data) + Size);
    }
    return B;
}

// ---------------------------------------------------------------- IDirectPlay8Address
struct Comp
{
    std::u16string Key;
    uint32_t Type = DT_STRING;
    FBytes Data;   // STRING: UTF-16LE with its terminator; DWORD 4 bytes; GUID 16
};
struct Addr
{
    std::vector<Comp> Comps;
    FBytes User;
};
std::map<uint32_t, Addr*> g_Addr;   // guest object -> its state (under the machine)
uint32_t g_VtAddr;

std::u16string Lower(std::u16string K)
{
    for (char16_t& C : K)
        if (C >= u'A' && C <= u'Z')
            C = (char16_t)(C + 32);
    return K;
}
Comp* Find(Addr& A, const std::u16string& Key)
{
    const std::u16string K = Lower(Key);
    for (Comp& C : A.Comps)
        if (Lower(C.Key) == K)
            return &C;
    return nullptr;
}
FBytes WBytes(const std::u16string& S)
{
    FBytes B((S.size() + 1) * 2, 0);
    memcpy(B.data(), S.c_str(), S.size() * 2);
    return B;
}
std::u16string WFrom(const FBytes& B)
{
    std::u16string S;
    for (size_t I = 0; I + 1 < B.size(); I += 2)
    {
        const char16_t C = (char16_t)(B[I] | B[I + 1] << 8);
        if (!C)
            break;
        S.push_back(C);
    }
    return S;
}
FBytes DBytes(uint32_t V)
{
    FBytes B(4);
    memcpy(B.data(), &V, 4);
    return B;
}
FBytes GBytes(const FGuid& G)
{
    FBytes B(16);
    memcpy(B.data(), &G, 16);
    return B;
}
void Set(Addr& A, const std::u16string& Key, uint32_t Type, FBytes Data)
{
    if (Comp* C = Find(A, Key))
    {
        C->Type = Type;
        C->Data = std::move(Data);
    }
    else
        A.Comps.push_back({Key, Type, std::move(Data)});
}
std::u16string GuidText(const FGuid& G)
{
    char T[48];
    snprintf(T, sizeof T, "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", G.Data1, G.Data2, G.Data3, G.Data4[0],
             G.Data4[1], G.Data4[2], G.Data4[3], G.Data4[4], G.Data4[5], G.Data4[6], G.Data4[7]);
    return Widen(T);
}
bool ParseGuid(std::u16string S, FGuid& G)
{
    if (S.size() == 38 && S.front() == u'{' && S.back() == u'}')
        S = S.substr(1, 36);
    if (S.size() != 36)
        return false;
    unsigned A, B, C, D[8];
    if (sscanf(Narrow(S).c_str(), "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &A, &B, &C, &D[0], &D[1], &D[2], &D[3], &D[4],
               &D[5], &D[6], &D[7]) != 11)
        return false;
    G.Data1 = A, G.Data2 = (uint16_t)B, G.Data3 = (uint16_t)C;
    for (int I = 0; I < 8; I++)
        G.Data4[I] = (uint8_t)D[I];
    return true;
}
bool UrlSafe(char16_t C)
{
    return (C >= u'a' && C <= u'z') || (C >= u'A' && C <= u'Z') || (C >= u'0' && C <= u'9') || C == u'.' || C == u'-' ||
           C == u'_';
}
void Escape(std::u16string& Out, char16_t C)
{
    if (UrlSafe(C) || C > 0xFF)
    {
        Out.push_back(C);
        return;
    }
    char T[4];
    snprintf(T, sizeof T, "%%%02X", (unsigned)C);
    Out += Widen(T);
}
// x-directplay:/provider=%7BEBFE7BA0-628D-11D2-AE0F-006097B01411%7D;hostname=10.0.0.2;port=2302
std::u16string BuildUrl(const Addr& A)
{
    std::u16string U = u"x-directplay:/";
    bool First = true;
    for (const Comp& C : A.Comps)
    {
        if (!First)
            U.push_back(u';');
        First = false;
        U += C.Key;
        U.push_back(u'=');
        if (C.Type == DT_DWORD && C.Data.size() == 4)
        {
            uint32_t V;
            memcpy(&V, C.Data.data(), 4);
            U += Widen(std::to_string(V));
        }
        else if (C.Type == DT_GUID && C.Data.size() == 16)
        {
            FGuid G;
            memcpy(&G, C.Data.data(), 16);
            U += u"%7B" + GuidText(G) + u"%7D";
        }
        else if (C.Type == DT_STRING)
            for (char16_t Ch : WFrom(C.Data))
                Escape(U, Ch);
        else
            for (uint8_t B : C.Data)
                Escape(U, B);
    }
    if (!A.User.empty())
    {
        U.push_back(u'#');
        for (uint8_t B : A.User)
            Escape(U, B);
    }
    return U;
}
int HexVal(char16_t C)
{
    return C >= u'0' && C <= u'9' ? C - u'0' : C >= u'a' && C <= u'f' ? C - u'a' + 10 : C >= u'A' && C <= u'F' ? C - u'A' + 10 : -1;
}
std::u16string Unescape(const std::u16string& S)
{
    std::u16string O;
    for (size_t I = 0; I < S.size(); I++)
        if (S[I] == u'%' && I + 2 < S.size() && HexVal(S[I + 1]) >= 0 && HexVal(S[I + 2]) >= 0)
        {
            O.push_back((char16_t)(HexVal(S[I + 1]) * 16 + HexVal(S[I + 2])));
            I += 2;
        }
        else
            O.push_back(S[I]);
    return O;
}
bool ParseUrl(const std::u16string& Url, Addr& Out)
{
    const std::u16string Header = u"x-directplay:/";
    if (Url.size() < Header.size() || Lower(Url.substr(0, Header.size())) != Header)
        return false;
    std::u16string Rest = Url.substr(Header.size());
    Addr A;
    if (const size_t Hash = Rest.find(u'#'); Hash != std::u16string::npos)
    {
        for (char16_t C : Unescape(Rest.substr(Hash + 1)))
            A.User.push_back((uint8_t)C);
        Rest.resize(Hash);
    }
    size_t At = 0;
    while (At <= Rest.size())
    {
        size_t End = Rest.find(u';', At);
        if (End == std::u16string::npos)
            End = Rest.size();
        const std::u16string Part = Rest.substr(At, End - At);
        At = End + 1;
        if (Part.empty())
            continue;
        const size_t Eq = Part.find(u'=');
        if (Eq == std::u16string::npos || Eq == 0)
            return false;
        const std::u16string Key = Lower(Part.substr(0, Eq)), Value = Unescape(Part.substr(Eq + 1));
        FGuid G;
        bool Digits = !Value.empty() && Value.size() <= 10;
        for (char16_t C : Value)
            Digits = Digits && C >= u'0' && C <= u'9';
        if ((Key == u"provider" || Key == u"device" || Key == u"applicationinstance" || Value.front() == u'{') &&
            ParseGuid(Value, G))
            Set(A, Key, DT_GUID, GBytes(G));
        else if (Digits)
            Set(A, Key, DT_DWORD, DBytes((uint32_t)strtoul(Narrow(Value).c_str(), nullptr, 10)));
        else
            Set(A, Key, DT_STRING, WBytes(Value));
    }
    Out = std::move(A);
    return true;
}

Addr* AddrOf(uint32_t Obj)
{
    const auto It = g_Addr.find(Obj);
    return It == g_Addr.end() ? nullptr : It->second;
}
uint32_t NewAddr(const Addr& A)
{
    const uint32_t O = hle_com_new(g_VtAddr, 12);
    g_Addr[O] = new Addr(A);
    return O;
}
void AddrRelease(uint32_t O)
{
    if (!O)
        return;
    const uint32_t N = MEM32(O + 4) - 1;
    MEM32(O + 4) = N;
    if (!N)
    {
        delete AddrOf(O);
        g_Addr.erase(O);
        hle_com_free(O);
    }
}
// A UDP endpoint as DirectPlay names it: the TCP/IP provider, the host's dotted address, the port.
Addr TcpipAddr(const FAddress& F)
{
    Addr A;
    Set(A, u"provider", DT_GUID, GBytes(SP_TCPIP));
    Set(A, u"hostname", DT_STRING, WBytes(Widen(F.HostText())));
    Set(A, u"port", DT_DWORD, DBytes(F.Port));
    return A;
}
Addr DeviceAddr(uint16_t Port)
{
    Addr A;
    Set(A, u"provider", DT_GUID, GBytes(SP_TCPIP));
    Set(A, u"device", DT_GUID, GBytes(kAllAdapters));
    Set(A, u"port", DT_DWORD, DBytes(Port));
    return A;
}
struct HostPort
{
    std::string Host;
    uint32_t Port = 0;
    bool bPort = false;
};
HostPort ReadHostPort(uint32_t Obj)
{
    HostPort H;
    Addr* A = AddrOf(Obj);
    if (!A)
        return H;
    if (Comp* C = Find(*A, u"hostname"); C && C->Type == DT_STRING)
        H.Host = Narrow(WFrom(C->Data));
    if (Comp* C = Find(*A, u"port"); C && C->Type == DT_DWORD && C->Data.size() == 4)
    {
        memcpy(&H.Port, C->Data.data(), 4);
        H.bPort = H.Port != 0;
    }
    return H;
}

// Copies a component or URL out to the caller's buffer, DirectPlay's way: too small (or no
// buffer) says how much it takes.
uint32_t PutOut(uint32_t Buf, uint32_t SizeVa, const void* Src, uint32_t Need)
{
    if (!SizeVa)
        return E_POINTER_;
    if (!Buf || R32(SizeVa) < Need)
    {
        W32(SizeVa, Need);
        return DPNERR_BUFFERTOOSMALL;
    }
    if (Need)
        memcpy(Gp(Buf), Src, Need);
    W32(SizeVa, Need);
    return DPN_OK;
}

void a_QueryInterface()   // (this, iid, &out)
{
    const FGuid Iid = RGuid(A32(1));
    if (!A32(2))
        RET(E_POINTER_, 3);
    if (Iid != IID_IUnknown_ && Iid != IID_Address)
    {
        LOG("IDirectPlay8Address::QueryInterface({%s}): not served\n", Narrow(GuidText(Iid)).c_str());
        W32(A32(2), 0);
        RET(E_NOINTERFACE_, 3);
    }
    W32(A32(2), A32(0));
    MEM32(A32(0) + 4) = MEM32(A32(0) + 4) + 1;
    RET(DPN_OK, 3);
}
void a_AddRef()
{
    const uint32_t N = MEM32(A32(0) + 4) + 1;
    MEM32(A32(0) + 4) = N;
    RET(N, 1);
}
void a_Release()
{
    const uint32_t O = A32(0), N = MEM32(O + 4) - 1;
    AddrRelease(O);
    RET(N, 1);
}
#define ADDR_OR(argc)            \
    Addr* A = AddrOf(A32(0));    \
    if (!A)                      \
        RET(E_FAIL_, argc);
void a_BuildFromURLW()   // (this, url)
{
    Trace("IDirectPlay8Address::BuildFromURLW");
    ADDR_OR(2);
    if (!A32(1))
        RET(E_POINTER_, 2);
    if (!ParseUrl(RWStr(A32(1)), *A))
        RET(DPNERR_INVALIDADDRESSFORMAT, 2);
    RET(DPN_OK, 2);
}
void a_BuildFromURLA()
{
    Trace("IDirectPlay8Address::BuildFromURLA");
    ADDR_OR(2);
    if (!A32(1))
        RET(E_POINTER_, 2);
    if (!ParseUrl(Widen(RAStr(A32(1))), *A))
        RET(DPNERR_INVALIDADDRESSFORMAT, 2);
    RET(DPN_OK, 2);
}
void a_Duplicate()   // (this, &new)
{
    Trace("IDirectPlay8Address::Duplicate");
    ADDR_OR(2);
    if (!A32(1))
        RET(E_POINTER_, 2);
    W32(A32(1), NewAddr(*A));
    RET(DPN_OK, 2);
}
void a_SetEqual()   // (this, other)
{
    Trace("IDirectPlay8Address::SetEqual");
    ADDR_OR(2);
    Addr* B = AddrOf(A32(1));
    if (!B)
        RET(E_POINTER_, 2);
    *A = *B;
    RET(DPN_OK, 2);
}
void a_IsEqual()
{
    Trace("IDirectPlay8Address::IsEqual");
    ADDR_OR(2);
    Addr* B = AddrOf(A32(1));
    if (!B)
        RET(E_POINTER_, 2);
    RET(Lower(BuildUrl(*A)) == Lower(BuildUrl(*B)) ? DPNSUCCESS_EQUAL : DPNSUCCESS_NOTEQUAL, 2);
}
void a_Clear()
{
    Trace("IDirectPlay8Address::Clear");
    ADDR_OR(1);
    *A = Addr();
    RET(DPN_OK, 1);
}
void a_GetURLW()   // (this, buffer, &chars)
{
    Trace("IDirectPlay8Address::GetURLW");
    ADDR_OR(3);
    const std::u16string U = BuildUrl(*A);
    if (!A32(2))
        RET(E_POINTER_, 3);
    const uint32_t Need = (uint32_t)U.size() + 1;
    if (!A32(1) || R32(A32(2)) < Need)
    {
        W32(A32(2), Need);
        RET(DPNERR_BUFFERTOOSMALL, 3);
    }
    memcpy(Gp(A32(1)), U.c_str(), Need * 2);
    W32(A32(2), Need);
    RET(DPN_OK, 3);
}
void a_GetURLA()
{
    Trace("IDirectPlay8Address::GetURLA");
    ADDR_OR(3);
    const std::string U = Narrow(BuildUrl(*A));
    if (!A32(2))
        RET(E_POINTER_, 3);
    const uint32_t Need = (uint32_t)U.size() + 1;
    if (!A32(1) || R32(A32(2)) < Need)
    {
        W32(A32(2), Need);
        RET(DPNERR_BUFFERTOOSMALL, 3);
    }
    memcpy(Gp(A32(1)), U.c_str(), Need);
    W32(A32(2), Need);
    RET(DPN_OK, 3);
}
uint32_t GetGuidComp(Addr& A, const char16_t* Key, uint32_t Out)
{
    Comp* C = Find(A, Key);
    if (!C || C->Type != DT_GUID || C->Data.size() != 16)
        return DPNERR_DOESNOTEXIST;
    if (!Out)
        return E_POINTER_;
    memcpy(Gp(Out), C->Data.data(), 16);
    return DPN_OK;
}
void a_GetSP()   // (this, &guid)
{
    Trace("IDirectPlay8Address::GetSP");
    ADDR_OR(2);
    RET(GetGuidComp(*A, u"provider", A32(1)), 2);
}
void a_SetSP()
{
    Trace("IDirectPlay8Address::SetSP");
    ADDR_OR(2);
    if (!A32(1))
        RET(E_POINTER_, 2);
    Set(*A, u"provider", DT_GUID, GBytes(RGuid(A32(1))));
    RET(DPN_OK, 2);
}
void a_GetDevice()
{
    Trace("IDirectPlay8Address::GetDevice");
    ADDR_OR(2);
    RET(GetGuidComp(*A, u"device", A32(1)), 2);
}
void a_SetDevice()
{
    Trace("IDirectPlay8Address::SetDevice");
    ADDR_OR(2);
    if (!A32(1))
        RET(E_POINTER_, 2);
    Set(*A, u"device", DT_GUID, GBytes(RGuid(A32(1))));
    RET(DPN_OK, 2);
}
void a_GetUserData()   // (this, buffer, &size)
{
    Trace("IDirectPlay8Address::GetUserData");
    ADDR_OR(3);
    if (A->User.empty())
        RET(DPNERR_DOESNOTEXIST, 3);
    RET(PutOut(A32(1), A32(2), A->User.data(), (uint32_t)A->User.size()), 3);
}
void a_SetUserData()   // (this, data, size)
{
    Trace("IDirectPlay8Address::SetUserData");
    ADDR_OR(3);
    A->User = RBytes(A32(1), A32(2));
    RET(DPN_OK, 3);
}
void a_GetNumComponents()
{
    Trace("IDirectPlay8Address::GetNumComponents");
    ADDR_OR(2);
    if (!A32(1))
        RET(E_POINTER_, 2);
    W32(A32(1), (uint32_t)A->Comps.size());
    RET(DPN_OK, 2);
}
void a_GetComponentByName()   // (this, name, buffer, &size, &type)
{
    Trace("IDirectPlay8Address::GetComponentByName");
    ADDR_OR(5);
    if (!A32(1))
        RET(E_POINTER_, 5);
    Comp* C = Find(*A, RWStr(A32(1)));
    if (!C)
        RET(DPNERR_DOESNOTEXIST, 5);
    const uint32_t Hr = PutOut(A32(2), A32(3), C->Data.data(), (uint32_t)C->Data.size());
    if (A32(4))
        W32(A32(4), C->Type);
    RET(Hr, 5);
}
void a_GetComponentByIndex()   // (this, index, name, &namechars, buffer, &size, &type)
{
    Trace("IDirectPlay8Address::GetComponentByIndex");
    ADDR_OR(7);
    if (A32(1) >= A->Comps.size())
        RET(DPNERR_DOESNOTEXIST, 7);
    const Comp& C = A->Comps[A32(1)];
    if (!A32(3) || !A32(5))
        RET(E_POINTER_, 7);
    const uint32_t NameNeed = (uint32_t)C.Key.size() + 1, DataNeed = (uint32_t)C.Data.size();
    const bool Small = !A32(2) || R32(A32(3)) < NameNeed || (DataNeed && (!A32(4) || R32(A32(5)) < DataNeed));
    W32(A32(3), NameNeed);
    W32(A32(5), DataNeed);
    if (A32(6))
        W32(A32(6), C.Type);
    if (Small)
        RET(DPNERR_BUFFERTOOSMALL, 7);
    memcpy(Gp(A32(2)), C.Key.c_str(), NameNeed * 2);
    if (DataNeed)
        memcpy(Gp(A32(4)), C.Data.data(), DataNeed);
    RET(DPN_OK, 7);
}
void a_AddComponent()   // (this, name, data, size, type)
{
    Trace("IDirectPlay8Address::AddComponent");
    ADDR_OR(5);
    if (!A32(1) || (!A32(2) && A32(3)))
        RET(E_POINTER_, 5);
    const std::u16string Key = Lower(RWStr(A32(1)));
    const uint32_t Size = A32(3), Type = A32(4);
    FBytes Data = RBytes(A32(2), Size);
    switch (Type)
    {
    case DT_STRING:
        Set(*A, Key, DT_STRING, WBytes(WFrom(Data)));
        break;
    case DT_STRING_ANSI:   // kept as Unicode, as DirectPlay keeps it
        Set(*A, Key, DT_STRING, WBytes(Widen(std::string(Data.begin(), std::find(Data.begin(), Data.end(), 0)))));
        break;
    case DT_DWORD:
        if (Size != 4)
            RET(E_INVALIDARG_, 5);
        Set(*A, Key, DT_DWORD, Data);
        break;
    case DT_GUID:
        if (Size != 16)
            RET(E_INVALIDARG_, 5);
        Set(*A, Key, DT_GUID, Data);
        break;
    case DT_BINARY:
        Set(*A, Key, DT_BINARY, Data);
        break;
    default:
        RET(E_INVALIDARG_, 5);
    }
    RET(DPN_OK, 5);
}
void a_BuildFromDPADDRESS()
{
    Trace("IDirectPlay8Address::BuildFromDPADDRESS: not supported");
    RET(DPNERR_UNSUPPORTED, 3);
}

// ---------------------------------------------------------------- packing for the game
struct DescView
{
    uint32_t Flags = 0, Max = 0, Cur = 0;
    FGuid Instance, Application;
    std::u16string Name, Password;
    bool bPassword = false;
    FBytes Reserved, AppReserved;
};
uint32_t DescSize(const DescView& D)
{
    return 72 + (uint32_t)(D.Name.size() + 1) * 2 + (D.bPassword ? (uint32_t)(D.Password.size() + 1) * 2 : 0) +
           (uint32_t)D.Reserved.size() + (uint32_t)D.AppReserved.size();
}
// DPN_APPLICATION_DESC with what it points at after it, at Buf (DescSize bytes).
void WriteDesc(uint32_t Buf, const DescView& D)
{
    W32(Buf, 72);
    W32(Buf + 4, D.Flags);
    WGuid(Buf + 8, D.Instance);
    WGuid(Buf + 24, D.Application);
    W32(Buf + 40, D.Max);
    W32(Buf + 44, D.Cur);
    uint32_t P = Buf + 72;
    auto Put = [&](const void* Src, uint32_t N) -> uint32_t {
        if (!N)
            return 0;
        memcpy(Gp(P), Src, N);
        const uint32_t At = P;
        P += N;
        return At;
    };
    W32(Buf + 48, Put(D.Name.c_str(), (uint32_t)(D.Name.size() + 1) * 2));
    W32(Buf + 52, D.bPassword ? Put(D.Password.c_str(), (uint32_t)(D.Password.size() + 1) * 2) : 0);
    W32(Buf + 56, Put(D.Reserved.data(), (uint32_t)D.Reserved.size()));
    W32(Buf + 60, (uint32_t)D.Reserved.size());
    W32(Buf + 64, Put(D.AppReserved.data(), (uint32_t)D.AppReserved.size()));
    W32(Buf + 68, (uint32_t)D.AppReserved.size());
}
uint32_t PackDesc(uint32_t Buf, uint32_t SizeVa, const DescView& D)
{
    if (!SizeVa)
        return E_POINTER_;
    const uint32_t Need = DescSize(D);
    if (!Buf || R32(SizeVa) < Need)
    {
        W32(SizeVa, Need);
        return DPNERR_BUFFERTOOSMALL;
    }
    WriteDesc(Buf, D);
    W32(SizeVa, Need);
    return DPN_OK;
}
// DPN_PLAYER_INFO with the name and data after it.
uint32_t PackPlayer(uint32_t Buf, uint32_t SizeVa, const std::u16string& Name, bool bName, const FBytes& Data, uint32_t Flags)
{
    if (!SizeVa)
        return E_POINTER_;
    const uint32_t NameB = bName ? (uint32_t)(Name.size() + 1) * 2 : 0;
    const uint32_t Need = 24 + NameB + (uint32_t)Data.size();
    if (!Buf || R32(SizeVa) < Need)
    {
        W32(SizeVa, Need);
        return DPNERR_BUFFERTOOSMALL;
    }
    W32(Buf, 24);
    W32(Buf + 4, INFO_NAME | INFO_DATA);
    W32(Buf + 8, NameB ? Buf + 24 : 0);
    if (NameB)
        memcpy(Gp(Buf + 24), Name.c_str(), NameB);
    W32(Buf + 12, Data.empty() ? 0 : Buf + 24 + NameB);
    if (!Data.empty())
        memcpy(Gp(Buf + 24 + NameB), Data.data(), Data.size());
    W32(Buf + 16, (uint32_t)Data.size());
    W32(Buf + 20, Flags);
    W32(SizeVa, Need);
    return DPN_OK;
}
// DPN_CONNECTION_INFO, as far as the caller's dwSize goes.
void PackConnection(uint32_t Buf, const FLinkStats& S)
{
    uint32_t F[23] = {};
    F[1] = S.RttMs;
    F[4] = (uint32_t)S.BytesSent;
    F[5] = (uint32_t)S.FramesSent;
    F[9] = (uint32_t)S.FramesRetried;
    F[11] = (uint32_t)S.FramesDropped;
    F[14] = (uint32_t)S.MessagesSent;
    F[15] = (uint32_t)S.MessagesTimedOut;
    F[18] = (uint32_t)S.BytesReceived;
    F[19] = (uint32_t)S.FramesReceived;
    F[22] = (uint32_t)S.MessagesReceived;
    const uint32_t Size = R32(Buf);
    for (uint32_t I = 1; I < 23 && 4 * (I + 1) <= Size; I++)
        W32(Buf + 4 * I, F[I]);
}
FAppDesc ReadDesc(uint32_t Va)
{
    FAppDesc D;
    D.Flags = R32(Va + 4);
    D.Instance = RGuid(Va + 8);
    D.Application = RGuid(Va + 24);
    D.MaxPlayers = R32(Va + 40);
    D.SessionName = RWStr(R32(Va + 48));
    D.Password = RWStr(R32(Va + 52));
    D.ApplicationReserved = RBytes(R32(Va + 64), R32(Va + 68));
    return D;
}
// DPN_SERVICE_PROVIDER_INFO entries: the TCP/IP provider, or its one adapter.
uint32_t EnumProviders(uint32_t SpVa, uint32_t Buf, uint32_t SizeVa, uint32_t CountVa)
{
    std::vector<std::pair<FGuid, std::u16string>> L;
    if (!SpVa)
        L.push_back({SP_TCPIP, u"DirectPlay8 TCP/IP Service Provider"});
    else if (RGuid(SpVa) == SP_TCPIP)
        L.push_back({kAllAdapters, u"All Adapters - IPv4"});
    else
        return DPNERR_DOESNOTEXIST;
    if (!SizeVa || !CountVa)
        return E_POINTER_;
    uint32_t Need = 32 * (uint32_t)L.size();
    for (auto& [G, N] : L)
        Need += (uint32_t)(N.size() + 1) * 2;
    W32(CountVa, (uint32_t)L.size());
    if (!Buf || R32(SizeVa) < Need)
    {
        W32(SizeVa, Need);
        return DPNERR_BUFFERTOOSMALL;
    }
    uint32_t Str = Buf + 32 * (uint32_t)L.size();
    for (size_t I = 0; I < L.size(); I++)
    {
        const uint32_t E = Buf + 32 * (uint32_t)I;
        W32(E, 0);
        WGuid(E + 4, L[I].first);
        memcpy(Gp(Str), L[I].second.c_str(), (L[I].second.size() + 1) * 2);
        W32(E + 20, Str);
        W32(E + 24, 0);
        W32(E + 28, 0);
        Str += (uint32_t)(L[I].second.size() + 1) * 2;
    }
    W32(SizeVa, Need);
    return DPN_OK;
}

// ---------------------------------------------------------------- network helpers
std::vector<std::array<uint8_t, 4>> LocalIpv4()
{
    std::vector<std::array<uint8_t, 4>> V;
    ifaddrs* List = nullptr;
    if (getifaddrs(&List) == 0)
    {
        for (ifaddrs* I = List; I; I = I->ifa_next)
            if (I->ifa_addr && I->ifa_addr->sa_family == AF_INET && (I->ifa_flags & IFF_UP) && !(I->ifa_flags & IFF_LOOPBACK))
            {
                std::array<uint8_t, 4> A;
                memcpy(A.data(), &((sockaddr_in*)I->ifa_addr)->sin_addr, 4);
                V.push_back(A);
            }
        freeifaddrs(List);
    }
    return V;
}
std::vector<std::array<uint8_t, 4>> BroadcastTargets()
{
    std::vector<std::array<uint8_t, 4>> V = {{255, 255, 255, 255}, {127, 0, 0, 1}};
    ifaddrs* List = nullptr;
    if (getifaddrs(&List) == 0)
    {
        for (ifaddrs* I = List; I; I = I->ifa_next)
            if (I->ifa_addr && I->ifa_addr->sa_family == AF_INET && (I->ifa_flags & IFF_UP) &&
                (I->ifa_flags & IFF_BROADCAST) && I->ifa_broadaddr)
            {
                std::array<uint8_t, 4> A;
                memcpy(A.data(), &((sockaddr_in*)I->ifa_broadaddr)->sin_addr, 4);
                bool Have = false;
                for (auto& B : V)
                    Have = Have || B == A;
                if (!Have)
                    V.push_back(A);
            }
        freeifaddrs(List);
    }
    return V;
}
bool Resolve(const std::string& Host, uint16_t Port, FAddress& Out)
{
    addrinfo Hints{}, *Res = nullptr;
    Hints.ai_family = AF_INET;
    Hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(Host.c_str(), nullptr, &Hints, &Res) != 0 || !Res)
        return false;
    Out = FAddress();
    Out.Family = 4;
    memcpy(Out.Ip.data(), &((sockaddr_in*)Res->ai_addr)->sin_addr, 4);
    Out.Port = Port;
    freeaddrinfo(Res);
    return true;
}
int OpenUdp(uint32_t Want, uint32_t First, uint32_t Last, uint16_t& Port)
{
    const int Fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (Fd < 0)
        return -1;
    const int One = 1, Buf = 1 << 20;
    setsockopt(Fd, SOL_SOCKET, SO_BROADCAST, &One, sizeof One);
    setsockopt(Fd, SOL_SOCKET, SO_RCVBUF, &Buf, sizeof Buf);
    fcntl(Fd, F_SETFL, fcntl(Fd, F_GETFL) | O_NONBLOCK);
    fcntl(Fd, F_SETFD, FD_CLOEXEC);
    if (Want)
        First = Last = Want;
    for (uint32_t P = First; P <= Last && P <= 65535; P++)
    {
        sockaddr_in A{};
        A.sin_family = AF_INET;
        A.sin_addr.s_addr = htonl(INADDR_ANY);
        A.sin_port = htons((uint16_t)P);
        if (bind(Fd, (sockaddr*)&A, sizeof A) == 0)
        {
            Port = (uint16_t)P;
            return Fd;
        }
    }
    close(Fd);
    return -1;
}

// ---------------------------------------------------------------- sessions
struct PlayerRec
{
    uint32_t Dpnid = 0;
    uint32_t Ctx = 0;   // the game's player context
    std::u16string Name;
    bool bName = false;
    FBytes Data;
    FAddress Address;
    bool bLocal = false;
    FLinkStats Stats{};
    uint32_t QMsgs = 0, QBytes = 0;
};
struct SendOp
{
    uint32_t Handle = 0, Ctx = 0, Result = DPN_OK, Start = 0;
    int Pending = 0;
    bool bNotify = true;
};
// Where every session was heard lately, by any of the game's objects. A host with several network adapters answers a
// search from each of them (Microsoft's DirectPlay opens one port per adapter, and a query to 127.0.0.1 reaches them all),
// but not every one of those addresses takes a connection from this machine: with a VPN up, that adapter's port answers
// the search and then ignores the CONNECT (measured). So a connection is tried at all of them, the one the game chose first.
struct HeardAt
{
    std::string Instance;
    FAddress Addr;
    uint32_t Time;
};
std::mutex g_HeardMu;
std::vector<HeardAt> g_Heard;   // the latest last

void NoteHeard(const std::string& Instance, const FAddress& Addr, uint32_t Now)
{
    std::lock_guard<std::mutex> L(g_HeardMu);
    std::erase_if(g_Heard, [&](const HeardAt& H) { return H.Addr == Addr || Now - H.Time > 60000; });
    if (g_Heard.size() >= 256)
        g_Heard.erase(g_Heard.begin());
    g_Heard.push_back({Instance, Addr, Now});
}
std::vector<FAddress> OtherAddresses(const FAddress& Addr)
{
    std::lock_guard<std::mutex> L(g_HeardMu);
    std::vector<FAddress> Out;
    for (const HeardAt& Chosen : g_Heard)
        if (Chosen.Addr == Addr)
            for (const HeardAt& H : g_Heard)
                if (H.Instance == Chosen.Instance && !(H.Addr == Addr) && Out.size() < 4)
                    Out.push_back(H.Addr);
    return Out;
}

struct EnumOp
{
    uint32_t Handle = 0, Ctx = 0;
    bool bApp = false, bSync = false, bNoBroadcast = false, bPort = false, bCancelled = false, bResolved = false;
    FGuid App;
    FBytes Data;
    std::string Host;
    uint32_t Port = 0, Count = 5, Interval = 1500, Timeout = 1500, Sent = 0, Next = 0, End = 0;
    uint32_t Result = DPN_OK;
    std::vector<FAddress> Targets;
    std::set<uint16_t> Payloads;
    std::set<std::string> Seen;   // sessions answered this round
};

struct Session;
thread_local Session* t_Session = nullptr;
std::map<uint32_t, uint32_t> g_Buffers;   // receive buffer handle -> guest data (under the machine)

struct Session final : IServerEvents, IClientEvents, ITransport, std::enable_shared_from_this<Session>
{
    const bool bServer;
    const uint32_t Self, Handler, UserCtx;
    Session(bool InServer, uint32_t InSelf, uint32_t InHandler, uint32_t InCtx)
        : bServer(InServer), Self(InSelf), Handler(InHandler), UserCtx(InCtx)
    {
    }
    ~Session() override
    {
        for (PlayerRec* P : Joining)
            delete P;
        for (int Fd : {Wake[0], Wake[1], Sock.load(), SvrSock.load()})
            if (Fd >= 0)
                close(Fd);
    }
    bool OnThread() const { return t_Session == this; }
    const char* Kind() const { return bServer ? "server" : "client"; }

    // ---- the thread
    std::atomic<bool> bQuit{false};
    int Wake[2] = {-1, -1};
    std::atomic<int> Sock{-1}, SvrSock{-1};
    std::atomic<uint16_t> Port{0};

    // ---- the network thread's alone
    std::unique_ptr<FServer> Srv;
    std::unique_ptr<FClient> Conn, Enumer;
    bool bConnDead = false, bConnectPending = false, bClosing = false, bSilent = false;
    uint32_t CloseStart = 0, LastTick = 0, LastRefresh = 0;
    std::vector<std::unique_ptr<EnumOp>> Enums;
    std::map<uint16_t, EnumOp*> ByPayload;
    uint32_t HostPlayerCtx = 0;
    std::set<std::string> Told;   // sessions found, logged once
    bool bSaidLooking = false;

    // ---- shared, under Mu
    std::mutex Mu;
    std::condition_variable Cv;
    std::deque<std::function<void()>> Cmds, Held;
    bool bHold = false, bExited = false, bClosed = false, bHosting = false;
    std::map<uint32_t, std::unique_ptr<PlayerRec>> Players;   // server: by DPNID, its own included
    std::set<PlayerRec*> Joining;                             // server: indicated, not created yet
    uint32_t LocalDpnid = 0;
    FAppDesc Desc;
    std::set<uint32_t> SyncWait;
    std::map<uint32_t, uint32_t> Finished;
    enum class CState
    {
        Idle,
        Connecting,
        Connected
    } CS = CState::Idle;
    uint32_t ConnectHandle = 0, ConnectCtx = 0, ServerDpnid = 0;
    FSendConnectInfo Info;   // client: what the server sent when we joined
    FAddress HostAddr;
    FLinkStats CStats{};
    uint32_t CQMsgs = 0, CQBytes = 0;
    std::set<uint32_t> LiveEnums;

    // ---- queue, waits
    void Poke()
    {
        if (Wake[1] >= 0)
        {
            const char C = 1;
            (void)!write(Wake[1], &C, 1);
        }
    }
    void Post(std::function<void()> F)
    {
        {
            std::lock_guard<std::mutex> L(Mu);
            (bHold ? Held : Cmds).push_back(std::move(F));
        }
        Poke();
    }
    // F first, then whatever was posted while held.
    void Publish(std::function<void()> F)
    {
        {
            std::lock_guard<std::mutex> L(Mu);
            Cmds.push_back(std::move(F));
            for (auto& H : Held)
                Cmds.push_back(std::move(H));
            Held.clear();
            bHold = false;
        }
        Poke();
    }
    void Hold()
    {
        std::lock_guard<std::mutex> L(Mu);
        bHold = true;
    }
    void ExpectSync(uint32_t H)
    {
        std::lock_guard<std::mutex> L(Mu);
        SyncWait.insert(H);
    }
    void Finish(uint32_t H, uint32_t Hr)
    {
        {
            std::lock_guard<std::mutex> L(Mu);
            if (!SyncWait.count(H))
                return;
            Finished[H] = Hr;
        }
        Cv.notify_all();
    }
    // Waits with the machine given up, so the network thread can run the game's handler.
    template <class Pred> void WaitFor(uint32_t Ms, Pred Done)
    {
        hle_block_begin();
        {
            std::unique_lock<std::mutex> L(Mu);
            Cv.wait_for(L, std::chrono::milliseconds(Ms), [&] { return Done() || bExited; });
        }
        hle_block_end();
    }
    uint32_t WaitFinished(uint32_t H)
    {
        WaitFor(24u * 3600u * 1000u, [&] { return Finished.count(H) != 0; });
        std::lock_guard<std::mutex> L(Mu);
        SyncWait.erase(H);
        const auto It = Finished.find(H);
        const uint32_t R = It != Finished.end() ? It->second : DPNERR_USERCANCEL;
        Finished.erase(H);
        return R;
    }

    // ---- start, stop
    bool Start()
    {
        if (pipe(Wake) != 0)
            return false;
        for (int Fd : Wake)
        {
            fcntl(Fd, F_SETFL, fcntl(Fd, F_GETFL) | O_NONBLOCK);
            fcntl(Fd, F_SETFD, FD_CLOEXEC);
        }
        auto* Arg = new std::shared_ptr<Session>(shared_from_this());
        pthread_attr_t A;
        pthread_attr_init(&A);
        pthread_attr_setdetachstate(&A, PTHREAD_CREATE_DETACHED);
        // The game's handler runs on this thread, and lifted calls nest on its stack.
        pthread_attr_setstacksize(&A, hle_thread_host_stack > (64u << 20) ? hle_thread_host_stack : (64u << 20));
        pthread_t T;
        const int R = pthread_create(&T, &A, &ThreadMain, Arg);
        pthread_attr_destroy(&A);
        if (R != 0)
        {
            delete Arg;
            return false;
        }
        return true;
    }
    static void* ThreadMain(void* P)
    {
        std::shared_ptr<Session> S = *(std::shared_ptr<Session>*)P;
        delete (std::shared_ptr<Session>*)P;
        S->Run();
        S->Srv.reset();
        S->Conn.reset();
        S->Enumer.reset();
        {
            std::lock_guard<std::mutex> L(S->Mu);
            S->bExited = true;
        }
        S->Cv.notify_all();
        return nullptr;
    }
    void Stop(bool bWait)
    {
        bQuit = true;
        Poke();
        if (bWait && !OnThread())
            WaitFor(3000, [&] { return bExited; });
    }
    // Close: what is under way is cancelled, the players (or the server) are told, and the
    // handler hears nothing after.
    void BeginClose()
    {
        Post([this] {
            const uint32_t Now = NowMs();
            for (auto& E : Enums)
                E->bCancelled = true;
            EnumTick(Now);
            if (!bServer && bConnectPending)
            {
                if (Conn)
                    Conn->Close(Now);
                ConnectDone(DPNERR_USERCANCEL, FBytes());
                Conn.reset();
            }
            if (bServer && Srv && Srv->IsHosting())
                Srv->Close(Now);
            else if (!bServer && Conn && Conn->GetState() == FClient::EState::Connected)
                Conn->Close(Now);
            bClosing = true;
            CloseStart = Now;
        });
    }
    void CheckClose(uint32_t Now)
    {
        if (!bClosing)
            return;
        const bool Done = bServer ? (!Srv || Srv->IsIdle())
                                  : (!Conn || Conn->GetState() == FClient::EState::Closed || Conn->GetState() == FClient::EState::Idle);
        if (!Done && (int32_t)(Now - CloseStart) < 5000)
            return;
        if (bServer && !Done)
            ForceDestroyAll();
        bClosing = false;
        bSilent = true;
        {
            std::lock_guard<std::mutex> L(Mu);
            bClosed = true;
            bHosting = false;
            CS = CState::Idle;
        }
        Cv.notify_all();
    }
    // The players a close could not see off are destroyed all the same, the server's own last.
    void ForceDestroyAll()
    {
        std::vector<std::pair<uint32_t, uint32_t>> Left;
        uint32_t Local = 0, LocalCtx = 0;
        {
            std::lock_guard<std::mutex> L(Mu);
            for (auto& [Id, P] : Players)
                if (P->bLocal)
                    Local = Id, LocalCtx = P->Ctx;
                else
                    Left.push_back({Id, P->Ctx});
        }
        if (Local)
            Left.push_back({Local, LocalCtx});
        for (auto& [Id, Ctx] : Left)
            DestroyEvent(Id, Ctx, DestroyReason::SessionTerminated);
        std::lock_guard<std::mutex> L(Mu);
        Players.clear();
    }

    // ---- the network thread
    void Run()
    {
        t_Session = this;
        std::vector<uint8_t> Buf(65536);
        LastTick = NowMs();
        for (;;)
        {
            // Asked to stop: first what was queued (a Close from the game's handler) and the close
            // that started.
            if (bQuit.load())
            {
                bool bQueued;
                {
                    std::lock_guard<std::mutex> L(Mu);
                    bQueued = !Cmds.empty();
                }
                if (!bQueued && !bClosing)
                    break;
            }
            pollfd Fd[3];
            nfds_t N = 0;
            Fd[N++] = {Wake[0], POLLIN, 0};
            if (Sock >= 0)
                Fd[N++] = {Sock.load(), POLLIN, 0};
            if (SvrSock >= 0)
                Fd[N++] = {SvrSock.load(), POLLIN, 0};
            poll(Fd, N, 10);
            char Tmp[64];
            while (read(Wake[0], Tmp, sizeof Tmp) > 0)
            {
            }
            Drain(Sock, false, Buf);
            Drain(SvrSock, true, Buf);
            RunCommands();
            const uint32_t Now = NowMs();
            if ((int32_t)(Now - LastTick) >= 10)
            {
                LastTick = Now;
                if (Srv)
                    Srv->Tick(Now);
                if (Enumer)
                    Enumer->Tick(Now);
                if (Conn)
                    Conn->Tick(Now);
                EnumTick(Now);
            }
            if (bConnDead)
            {
                bConnDead = false;
                Conn.reset();
            }
            if ((int32_t)(Now - LastRefresh) >= 250)
            {
                LastRefresh = Now;
                Refresh();
            }
            CheckClose(Now);
        }
    }
    void Drain(int Fd, bool bDpnsvr, std::vector<uint8_t>& Buf)
    {
        if (Fd < 0)
            return;
        for (int I = 0; I < 512; I++)
        {
            sockaddr_in A{};
            socklen_t L = sizeof A;
            const ssize_t N = recvfrom(Fd, Buf.data(), Buf.size(), 0, (sockaddr*)&A, &L);
            if (N <= 0)
                break;
            if (A.sin_family != AF_INET)
                continue;
            FAddress From;
            From.Family = 4;
            memcpy(From.Ip.data(), &A.sin_addr, 4);
            From.Port = ntohs(A.sin_port);
            const uint8_t* D = Buf.data();
            const size_t Size = (size_t)N;
            const uint32_t Now = NowMs();
            const bool bEnum = Size >= 2 && D[0] == 0;
            if (bServer)
            {
                // DPNSVR's port takes enumeration queries only, answered from the game port.
                if (bDpnsvr && !(bEnum && D[1] == kEnumQueryCommand))
                    continue;
                if (Srv)
                    Srv->OnDatagram(From, D, Size, Now);
            }
            else if (bEnum)
            {
                if (Verbose())
                {
                    FEnumResponse R;
                    const bool bRead = D[1] == kEnumResponseCommand && FEnumResponse::Read(D, Size, R);
                    if (!bRead || !Enumer)
                    {
                        char What[96];
                        snprintf(What, sizeof What, "client: %s from %s:%u", !Enumer ? "enumeration packet while not searching"
                                 : D[1] == kEnumResponseCommand ? "unreadable enumeration reply" : "unexpected enumeration packet",
                                 From.HostText().c_str(), From.Port);
                        Dump(What, D, Size);
                    }
                }
                if (Enumer && D[1] == kEnumResponseCommand)
                    Enumer->OnDatagram(From, D, Size, Now);
            }
            else if (Conn)
                Conn->OnDatagram(From, D, Size, Now);
        }
    }
    void RunCommands()
    {
        std::deque<std::function<void()>> Q;
        {
            std::lock_guard<std::mutex> L(Mu);
            Q.swap(Cmds);
        }
        for (auto& F : Q)
            F();
    }
    void Refresh()
    {
        std::lock_guard<std::mutex> L(Mu);
        if (Srv)
            for (auto& [Id, P] : Players)
                if (!P->bLocal)
                {
                    if (const FLinkStats* St = Srv->GetLinkStats(Id))
                        P->Stats = *St;
                    Srv->GetSendQueueInfo(Id, P->QMsgs, P->QBytes);
                }
        if (Conn && Conn->GetState() == FClient::EState::Connected)
        {
            CStats = Conn->GetLinkStats();
            Conn->GetSendQueueInfo(CQMsgs, CQBytes);
        }
    }

    // ---- ITransport
    void SendTo(const FAddress& To, const uint8_t* Data, size_t Size) override
    {
        const int Fd = Sock.load();
        if (Fd < 0 || To.Family != 4)
            return;
        sockaddr_in A{};
        A.sin_family = AF_INET;
        A.sin_port = htons(To.Port);
        memcpy(&A.sin_addr, To.Ip.data(), 4);
        sendto(Fd, Data, Size, 0, (sockaddr*)&A, sizeof A);
    }

    // ---- to the game (under the machine; any thread)
    uint32_t Call(uint32_t Type, uint32_t Msg)
    {
        if (!Handler || bSilent)
            return DPN_OK;
        const uint32_t A[3] = {UserCtx, Type, Msg};
        return hle_call_guest(Handler, 3, A);
    }
    void ReturnBufferEvent(uint32_t Buf, uint32_t Ctx)
    {
        Machine M;
        const uint32_t Msg = GAlloc(16);
        W32(Msg, 16);
        W32(Msg + 4, DPN_OK);
        W32(Msg + 8, Buf);
        W32(Msg + 12, Ctx);
        Call(MSG_RETURN_BUFFER, Msg);
        GFree(Msg);
    }
    void AsyncComplete(uint32_t H, uint32_t Ctx, uint32_t Hr)
    {
        {
            Machine M;
            const uint32_t Msg = GAlloc(16);
            W32(Msg, 16);
            W32(Msg + 4, H);
            W32(Msg + 8, Ctx);
            W32(Msg + 12, Hr);
            Call(MSG_ASYNC_OP_COMPLETE, Msg);
            GFree(Msg);
        }
        Finish(H, Hr);
    }
    void ReceiveEvent(uint32_t From, uint32_t PlayerCtx, const FBytes& Data)
    {
        Machine M;
        const uint32_t Buf = GCopy(Data.data(), Data.size());
        const uint32_t H = NewHandle();
        const uint32_t Msg = GAlloc(24);
        W32(Msg, 24);
        W32(Msg + 4, From);
        W32(Msg + 8, PlayerCtx);
        W32(Msg + 12, Buf);
        W32(Msg + 16, (uint32_t)Data.size());
        W32(Msg + 20, H);
        const uint32_t Hr = Call(MSG_RECEIVE, Msg);
        GFree(Msg);
        if (Hr == DPNSUCCESS_PENDING && Buf)
            g_Buffers[H] = Buf;   // until ReturnBuffer
        else
            GFree(Buf);
    }
    void SendPart(SendOp* Op, uint32_t Hr, uint32_t Ms)
    {
        if (Hr != DPN_OK)
            Op->Result = Hr;
        if (--Op->Pending > 0)
            return;
        if (Op->bNotify)
        {
            Machine M;
            const uint32_t Msg = GAlloc(28);
            W32(Msg, 20);
            W32(Msg + 4, Op->Handle);
            W32(Msg + 8, Op->Ctx);
            W32(Msg + 12, Op->Result);
            W32(Msg + 16, Ms ? Ms : NowMs() - Op->Start);
            Call(MSG_SEND_COMPLETE, Msg);
            GFree(Msg);
        }
        Finish(Op->Handle, Op->Result);
        delete Op;
    }
    void DestroyEvent(uint32_t Dpnid, uint32_t Ctx, uint32_t Reason)
    {
        Machine M;
        const uint32_t Msg = GAlloc(16);
        W32(Msg, 16);
        W32(Msg + 4, Dpnid);
        W32(Msg + 8, Ctx);
        W32(Msg + 12, Reason);
        Call(MSG_DESTROY_PLAYER, Msg);
        GFree(Msg);
    }

    // ---- IServerEvents (inside DPNet: the network thread, or Host's caller)
    bool ServerEnumQuery(const FAddress& From, const FBytes& Query, FBytes& Response) override
    {
        uint32_t Hr, RData, RCtx;
        {
            Machine M;
            const uint32_t Sender = NewAddr(TcpipAddr(From)), Device = NewAddr(DeviceAddr(Port));
            const uint32_t Data = GCopy(Query.data(), Query.size());
            const uint32_t Msg = GAlloc(36);
            W32(Msg, 36);
            W32(Msg + 4, Sender);
            W32(Msg + 8, Device);
            W32(Msg + 12, Data);
            W32(Msg + 16, (uint32_t)Query.size());
            W32(Msg + 20, kMaxEnumResponse);
            Hr = Call(MSG_ENUM_HOSTS_QUERY, Msg);
            RData = R32(Msg + 24);
            const uint32_t RSize = R32(Msg + 28);
            RCtx = R32(Msg + 32);
            if (Hr == DPN_OK && RData && RSize)
                Response = RBytes(RData, RSize < kMaxEnumResponse ? RSize : kMaxEnumResponse);
            GFree(Msg);
            GFree(Data);
            AddrRelease(Sender);
            AddrRelease(Device);
        }
        if (RData)
            ReturnBufferEvent(RData, RCtx);   // DirectPlay is done with the reply's buffer
        if (Verbose())
            LOG("server: enumeration from %s:%u%s\n", From.HostText().c_str(), From.Port, Hr == DPN_OK ? "" : " (not answered)");
        return Hr == DPN_OK;
    }
    bool ServerIndicateConnect(const FAddress& From, const FPlayerConnectInfo& In, void*& PlayerContext, FBytes& Reply) override
    {
        auto Rec = std::make_unique<PlayerRec>();
        Rec->Name = In.Name;
        Rec->bName = !In.Name.empty();
        Rec->Data = In.Data;
        Rec->Address = From;
        uint32_t Hr, RData, RCtx;
        {
            Machine M;
            const uint32_t Connect = GCopy(In.ConnectData.data(), In.ConnectData.size());
            const uint32_t Player = NewAddr(TcpipAddr(From)), Device = NewAddr(DeviceAddr(Port));
            const uint32_t Msg = GAlloc(36);
            W32(Msg, 36);
            W32(Msg + 4, Connect);
            W32(Msg + 8, (uint32_t)In.ConnectData.size());
            W32(Msg + 28, Player);
            W32(Msg + 32, Device);
            Hr = Call(MSG_INDICATE_CONNECT, Msg);
            RData = R32(Msg + 12);
            const uint32_t RSize = R32(Msg + 16);
            RCtx = R32(Msg + 20);
            Rec->Ctx = R32(Msg + 24);
            if (RData && RSize)
                Reply = RBytes(RData, RSize);
            GFree(Msg);
            GFree(Connect);
            AddrRelease(Player);
            AddrRelease(Device);
        }
        if (RData)
            ReturnBufferEvent(RData, RCtx);
        LOG("server: %s:%u (\"%s\") asks to join: %s\n", From.HostText().c_str(), From.Port, Narrow(In.Name).c_str(),
            Hr == DPN_OK ? "let in" : "refused by the game");
        Dump("server: the player's join data", In.ConnectData.data(), In.ConnectData.size());
        Dump("server: the game's reply", Reply.data(), Reply.size());
        if (Hr != DPN_OK)
            return false;
        PlayerRec* P = Rec.release();
        {
            std::lock_guard<std::mutex> L(Mu);
            Joining.insert(P);
        }
        PlayerContext = P;
        return true;
    }
    void ServerIndicatedConnectAborted(void* PlayerContext) override
    {
        PlayerRec* P = (PlayerRec*)PlayerContext;
        {
            Machine M;
            const uint32_t Msg = GAlloc(8);
            W32(Msg, 8);
            W32(Msg + 4, P ? P->Ctx : 0);
            Call(MSG_INDICATED_CONNECT_ABORTED, Msg);
            GFree(Msg);
        }
        std::lock_guard<std::mutex> L(Mu);
        Joining.erase(P);
        delete P;
    }
    void ServerCreatePlayer(uint32_t Dpnid, void* PlayerContext) override
    {
        PlayerRec* P = (PlayerRec*)PlayerContext;
        {
            std::lock_guard<std::mutex> L(Mu);
            std::unique_ptr<PlayerRec> Own;
            if (P)
            {
                Joining.erase(P);
                Own.reset(P);
            }
            else   // the server's own player, made by Host
            {
                Own = std::make_unique<PlayerRec>();
                Own->bLocal = true;
                Own->Ctx = HostPlayerCtx;
                P = Own.get();
                LocalDpnid = Dpnid;
            }
            P->Dpnid = Dpnid;
            Players[Dpnid] = std::move(Own);
        }
        uint32_t Ctx;
        {
            Machine M;
            const uint32_t Msg = GAlloc(12);
            W32(Msg, 12);
            W32(Msg + 4, Dpnid);
            W32(Msg + 8, P->Ctx);
            Call(MSG_CREATE_PLAYER, Msg);
            Ctx = R32(Msg + 8);   // the game may set the context here
            GFree(Msg);
        }
        std::lock_guard<std::mutex> L(Mu);
        if (const auto It = Players.find(Dpnid); It != Players.end())
            It->second->Ctx = Ctx;
        if (!P->bLocal)
            LOG("server: player %08X joined from %s:%u\n", Dpnid, P->Address.HostText().c_str(), P->Address.Port);
    }
    void ServerDestroyPlayer(uint32_t Dpnid, void* /*PlayerContext*/, uint32_t Reason) override
    {
        uint32_t Ctx = 0;
        bool bKnown;
        {
            std::lock_guard<std::mutex> L(Mu);
            const auto It = Players.find(Dpnid);
            bKnown = It != Players.end();
            if (bKnown)
                Ctx = It->second->Ctx;
        }
        if (!bKnown)
            return;
        DestroyEvent(Dpnid, Ctx, Reason);
        std::lock_guard<std::mutex> L(Mu);
        if (Dpnid != LocalDpnid)
            LOG("server: player %08X left (reason %u)\n", Dpnid, Reason);
        Players.erase(Dpnid);
    }
    void ServerReceive(uint32_t Dpnid, void* /*PlayerContext*/, FBytes&& Data) override
    {
        uint32_t Ctx = 0;
        {
            std::lock_guard<std::mutex> L(Mu);
            if (const auto It = Players.find(Dpnid); It != Players.end())
                Ctx = It->second->Ctx;
        }
        ReceiveEvent(Dpnid, Ctx, Data);
    }
    void ServerSendComplete(uint64_t /*Handle*/, void* UserContext, bool bOk, uint32_t SendTimeMs) override
    {
        if (UserContext)
            SendPart((SendOp*)UserContext, bOk ? DPN_OK : DPNERR_CONNECTIONLOST, SendTimeMs);
    }

    // ---- IClientEvents (inside DPNet, on the network thread)
    void ClientEnumResponse(const FAddress& From, const FEnumResponse& R, uint32_t RoundTripMs) override
    {
        const auto It = ByPayload.find(R.EnumPayload);
        if (It == ByPayload.end() || It->second->bCancelled)
        {
            if (Verbose())
                LOG("client: \"%s\" at %s:%u answered a search that is over (query %04X)\n", Narrow(R.SessionName).c_str(),
                    From.HostText().c_str(), From.Port, R.EnumPayload);
            return;
        }
        EnumOp& E = *It->second;
        const std::string Instance = R.Instance.ToString();
        NoteHeard(Instance, From, NowMs());
        const bool bNewAddress = Told.insert(Instance + "@" + From.HostText() + ":" + std::to_string(From.Port)).second;
        // One answer per session a round, however many of the queries reached it (broadcast and
        // 127.0.0.1, DPNSVR's port and the game's).
        if (!E.Seen.insert(Instance).second)
        {
            if (bNewAddress)
                LOG("client: \"%s\" answers at %s:%u too\n", Narrow(R.SessionName).c_str(), From.HostText().c_str(), From.Port);
            return;
        }
        DescView D;
        // Microsoft's DirectPlay leaves DPNSESSION_CLIENT_SERVER out of the flags it answers
        // with (Dungeon Siege hosting on Windows: 0), and this one puts it in. Only such sessions
        // answer a client, so it is said here either way and the game sees the two alike.
        D.Flags = R.Flags | SessionFlags::ClientServer;
        D.Max = R.MaxPlayers;
        D.Cur = R.CurrentPlayers;
        D.Instance = R.Instance;
        D.Application = R.Application;
        D.Name = R.SessionName;
        D.AppReserved = R.ApplicationReserved;
        Machine M;
        const uint32_t Desc = GAlloc(DescSize(D));
        WriteDesc(Desc, D);
        const uint32_t Sender = NewAddr(TcpipAddr(From)), Device = NewAddr(DeviceAddr(Port));
        const uint32_t Data = GCopy(R.UserData.data(), R.UserData.size());
        const uint32_t Msg = GAlloc(32);
        W32(Msg, 32);
        W32(Msg + 4, Sender);
        W32(Msg + 8, Device);
        W32(Msg + 12, Desc);
        W32(Msg + 16, Data);
        W32(Msg + 20, (uint32_t)R.UserData.size());
        W32(Msg + 24, E.Ctx);
        W32(Msg + 28, RoundTripMs);
        if (Told.insert(Instance).second)
            LOG("client: found \"%s\" at %s:%u, %u of %u players\n", Narrow(R.SessionName).c_str(), From.HostText().c_str(),
                From.Port, R.CurrentPlayers, R.MaxPlayers);
        Call(MSG_ENUM_HOSTS_RESPONSE, Msg);
        GFree(Msg);
        GFree(Data);
        GFree(Desc);
        AddrRelease(Sender);
        AddrRelease(Device);
    }
    void ClientConnectComplete(uint32_t Result, const FBytes& Reply) override
    {
        const uint32_t Hr = Result ? Result : DPN_OK;
        if (Hr == DPN_OK && Conn)
        {
            const FSendConnectInfo& S = Conn->GetSessionInfo();
            std::lock_guard<std::mutex> L(Mu);
            HostAddr = Conn->GetHost();   // the address that answered
            Info = S;
            ServerDpnid = 0;
            for (const FNameTableEntry& E : S.Entries)
                if (E.Flags & EntryFlags::Server)
                    ServerDpnid = E.Dpnid;
            LOG("client: joined \"%s\" at %s:%u as player %08X\n", Narrow(S.SessionName).c_str(), HostAddr.HostText().c_str(),
                HostAddr.Port, S.Dpnid);
        }
        else
        {
            LOG("client: joining %s:%u failed (%08X)\n", HostAddr.HostText().c_str(), HostAddr.Port, Hr);
            bConnDead = true;
        }
        Dump("client: the host's reply", Reply.data(), Reply.size());
        ConnectDone(Hr, Reply);
    }
    void ConnectDone(uint32_t Hr, const FBytes& Reply)
    {
        if (!bConnectPending)
            return;
        bConnectPending = false;
        uint32_t H, Ctx;
        {
            std::lock_guard<std::mutex> L(Mu);
            CS = Hr == DPN_OK ? CState::Connected : CState::Idle;
            H = ConnectHandle, Ctx = ConnectCtx;
        }
        {
            Machine M;
            const uint32_t Data = GCopy(Reply.data(), Reply.size());
            const uint32_t Msg = GAlloc(32);
            W32(Msg, 24);
            W32(Msg + 4, H);
            W32(Msg + 8, Ctx);
            W32(Msg + 12, Hr);
            W32(Msg + 16, Data);
            W32(Msg + 20, (uint32_t)Reply.size());
            Call(MSG_CONNECT_COMPLETE, Msg);
            GFree(Msg);
            GFree(Data);
        }
        Finish(H, Hr);
    }
    void ClientReceive(FBytes&& Data) override
    {
        uint32_t From;
        {
            std::lock_guard<std::mutex> L(Mu);
            From = ServerDpnid;
        }
        ReceiveEvent(From, 0, Data);
    }
    void ClientSendComplete(uint64_t /*Handle*/, void* UserContext, bool bOk, uint32_t SendTimeMs) override
    {
        if (UserContext)
            SendPart((SendOp*)UserContext, bOk ? DPN_OK : DPNERR_CONNECTIONLOST, SendTimeMs);
    }
    void ClientTerminated(bool bByHost, const FBytes& Data, ECloseReason Reason) override
    {
        bool bWas;
        {
            std::lock_guard<std::mutex> L(Mu);
            bWas = CS == CState::Connected;
            if (bWas)
                CS = CState::Idle;
        }
        bConnDead = true;
        if (!bWas || bClosing)
            return;
        LOG("client: the session ended (%s, reason %d)\n", bByHost ? "closed by the host" : "connection lost", (int)Reason);
        Machine M;
        const uint32_t Buf = GCopy(Data.data(), Data.size());
        const uint32_t Msg = GAlloc(16);
        W32(Msg, 16);
        W32(Msg + 4, bByHost ? DPNERR_HOSTTERMINATEDSESSION : DPNERR_CONNECTIONLOST);
        W32(Msg + 8, Buf);
        W32(Msg + 12, (uint32_t)Data.size());
        Call(MSG_TERMINATE_SESSION, Msg);
        GFree(Msg);
        GFree(Buf);
    }

    // ---- commands (the network thread)
    void DoSendTo(SendOp* Op, uint32_t To, uint32_t Flags, const FBytes& Data)
    {
        std::vector<uint32_t> Targets;
        bool bLoop = false;
        uint32_t Local, LocalCtx = 0;
        {
            std::lock_guard<std::mutex> L(Mu);
            Local = LocalDpnid;
            if (To == 0)
            {
                for (auto& [Id, P] : Players)
                    if (!P->bLocal)
                        Targets.push_back(Id);
                bLoop = Local && !(Flags & SEND_NOLOOPBACK);
            }
            else if (To == Local)
                bLoop = true;
            else if (Players.count(To))
                Targets.push_back(To);
            if (bLoop)
                if (const auto It = Players.find(Local); It != Players.end())
                    LocalCtx = It->second->Ctx;
        }
        Op->Pending = (int)Targets.size() + 1;   // the last part (below) completes it, not a part done at once
        const uint32_t Dflags = Flags & 0x1FFu & ~(SEND_NOCOMPLETE | SEND_NOCOPY);
        for (const uint32_t Id : Targets)
        {
            uint64_t H = 0;
            if (!Srv || !Srv->SendTo(Id, Data.data(), Data.size(), Dflags, Op, &H, NowMs()))
                SendPart(Op, DPNERR_INVALIDPLAYER, 0);
        }
        if (bLoop)
            ReceiveEvent(Local, LocalCtx, Data);
        SendPart(Op, DPN_OK, 0);
    }
    void DoSend(SendOp* Op, uint32_t Flags, const FBytes& Data)
    {
        Op->Pending = 2;
        uint64_t H = 0;
        const uint32_t Dflags = Flags & 0x1FFu & ~(SEND_NOCOMPLETE | SEND_NOCOPY);
        if (!Conn || Conn->GetState() != FClient::EState::Connected || !Conn->Send(Data.data(), Data.size(), Dflags, Op, &H, NowMs()))
            SendPart(Op, DPNERR_CONNECTIONLOST, 0);
        SendPart(Op, DPN_OK, 0);
    }
    void StartEnum(EnumOp* Raw)
    {
        std::unique_ptr<EnumOp> E(Raw);
        if (!Enumer)
            Enumer = std::make_unique<FClient>(*this, *this);
        std::vector<uint16_t> Ports;
        if (E->bPort)
            Ports.push_back((uint16_t)E->Port);
        else
            Ports = {kDpnsvrPort, kFirstPort};
        if (!E->Host.empty())
        {
            FAddress A;
            if (!Resolve(E->Host, 0, A))
            {
                LOG("client: cannot resolve \"%s\"\n", E->Host.c_str());
                E->Result = DPNERR_INVALIDHOSTADDRESS;
                E->bCancelled = true;
            }
            else
                for (uint16_t P : Ports)
                {
                    A.Port = P;
                    E->Targets.push_back(A);
                }
        }
        else if (!E->bNoBroadcast)
        {
            for (auto& Ip : BroadcastTargets())
                for (uint16_t P : Ports)
                    E->Targets.push_back(FAddress::Ipv4(Ip[0], Ip[1], Ip[2], Ip[3], P));
            // And every game port of this machine. A second copy here (the Windows game in Wine,
            // another instance) finds 2302 taken and hosts higher up; tried with the Windows game
            // hosting in CrossOver on 2351, nothing answered through 6073 either. Loopback only.
            if (!E->bPort)
                for (uint32_t P = kFirstPort + 1; P <= kLastPort; P++)
                    E->Targets.push_back(FAddress::Ipv4(127, 0, 0, 1, (uint16_t)P));
        }
        if (!bSaidLooking)
        {
            bSaidLooking = true;
            LOG("client: looking for sessions (%s, %zu addresses)\n", E->Host.empty() ? "broadcast" : E->Host.c_str(),
                E->Targets.size());
        }
        E->Next = NowMs();
        Enums.push_back(std::move(E));
    }
    void EnumTick(uint32_t Now)
    {
        for (size_t I = 0; I < Enums.size();)
        {
            EnumOp& E = *Enums[I];
            if (!E.bCancelled && (E.Count == INFINITE_ || E.Sent < E.Count) && (int32_t)(Now - E.Next) >= 0)
            {
                E.Seen.clear();
                for (const FAddress& T : E.Targets)
                {
                    const uint16_t Pl = Enumer->EnumHosts(T, E.bApp ? &E.App : nullptr, E.Data, Now);
                    E.Payloads.insert(Pl);
                    ByPayload[Pl] = &E;
                }
                E.Sent++;
                E.Next = Now + E.Interval;
                if (E.Count != INFINITE_ && E.Sent >= E.Count)
                    E.End = Now + (E.Timeout == INFINITE_ ? 0x7FFFFFFFu : E.Timeout);
            }
            const bool bDone = E.bCancelled || (E.Count != INFINITE_ && E.Sent >= E.Count && (int32_t)(Now - E.End) >= 0);
            if (!bDone)
            {
                I++;
                continue;
            }
            for (uint16_t Pl : E.Payloads)
                ByPayload.erase(Pl);
            const uint32_t Hr = E.Result != DPN_OK ? E.Result : E.bCancelled ? DPNERR_USERCANCEL : DPN_OK;
            {
                std::lock_guard<std::mutex> L(Mu);
                LiveEnums.erase(E.Handle);
            }
            if (E.bSync)
                Finish(E.Handle, Hr);
            else
                AsyncComplete(E.Handle, E.Ctx, Hr);
            Enums.erase(Enums.begin() + (ptrdiff_t)I);
        }
    }
    void Cancel(uint32_t H, uint32_t Flags)
    {
        for (auto& E : Enums)
            if (H ? E->Handle == H : (Flags & (CANCEL_ENUM | CANCEL_ALL)) != 0)
                E->bCancelled = true;
        EnumTick(NowMs());
        if (bConnectPending && (H ? H == ConnectHandle : (Flags & (CANCEL_CONNECT | CANCEL_ALL)) != 0))
        {
            if (Conn)
                Conn->Close(NowMs());
            ConnectDone(DPNERR_USERCANCEL, FBytes());
            Conn.reset();
        }
    }
    void StartConnect(const FConnectRequest& Req, const HostPort& Hp)
    {
        FAddress A;
        bConnectPending = true;
        if (!Resolve(Hp.Host, (uint16_t)(Hp.bPort ? Hp.Port : kFirstPort), A))
        {
            LOG("client: cannot resolve \"%s\"\n", Hp.Host.c_str());
            ConnectDone(DPNERR_INVALIDHOSTADDRESS, FBytes());
            return;
        }
        HostAddr = A;
        bConnDead = false;   // the link this replaces is gone with it
        Conn = std::make_unique<FClient>(*this, *this);
        const std::vector<FAddress> Others = OtherAddresses(A);
        std::string Also;
        for (const FAddress& O : Others)
            Also += ", or " + O.HostText() + ":" + std::to_string(O.Port);
        LOG("client: joining %s:%u%s\n", A.HostText().c_str(), A.Port, Also.c_str());
        if (!Conn->Connect(A, Req, arc4random(), NowMs(), Others))
        {
            ConnectDone(E_FAIL_, FBytes());
            Conn.reset();
        }
    }
};

// ---------------------------------------------------------------- the COM objects
struct Obj
{
    bool bServer = false;
    std::shared_ptr<Session> S;   // from Initialize to Close
    uint32_t Caps[5] = {20, 0, 200, 14, 25000};   // DPN_CAPS
    uint32_t SpThreads = 3, SpBuffer = 8192;
    std::u16string InfoName;
    bool bInfoName = false;
    FBytes InfoData;
};
std::map<uint32_t, Obj*> g_Obj;   // guest object -> its state (under the machine)
uint32_t g_VtClient, g_VtServer;

Obj* GetObj(uint32_t Self)
{
    const auto It = g_Obj.find(Self);
    return It == g_Obj.end() ? nullptr : It->second;
}
std::shared_ptr<Session> Sess(uint32_t Self)
{
    Obj* O = GetObj(Self);
    return O ? O->S : nullptr;
}
void CloseSession(Obj* O)
{
    if (!O || !O->S)
        return;
    std::shared_ptr<Session> S = std::move(O->S);
    O->S.reset();
    S->BeginClose();
    const bool bHere = S->OnThread();
    if (!bHere)
        S->WaitFor(6000, [&] { return S->bClosed; });
    S->Stop(!bHere);
}

void o_QueryInterface()   // (this, iid, &out)
{
    Obj* O = GetObj(A32(0));
    const FGuid Iid = RGuid(A32(1));
    if (!A32(2))
        RET(E_POINTER_, 3);
    if (!O || (Iid != IID_IUnknown_ && Iid != (O->bServer ? IID_Server : IID_Client)))
    {
        LOG("%s::QueryInterface({%s}): not served\n", O && O->bServer ? "IDirectPlay8Server" : "IDirectPlay8Client",
            Narrow(GuidText(Iid)).c_str());
        W32(A32(2), 0);
        RET(E_NOINTERFACE_, 3);
    }
    W32(A32(2), A32(0));
    MEM32(A32(0) + 4) = MEM32(A32(0) + 4) + 1;
    RET(DPN_OK, 3);
}
void o_AddRef()
{
    const uint32_t N = MEM32(A32(0) + 4) + 1;
    MEM32(A32(0) + 4) = N;
    RET(N, 1);
}
void o_Release()
{
    const uint32_t Self = A32(0), N = MEM32(Self + 4) - 1;
    MEM32(Self + 4) = N;
    if (!N)
    {
        Obj* O = GetObj(Self);
        CloseSession(O);
        delete O;
        g_Obj.erase(Self);
        hle_com_free(Self);
    }
    RET(N, 1);
}
void o_Initialize()   // (this, context, handler, flags)
{
    Obj* O = GetObj(A32(0));
    Trace(O && O->bServer ? "IDirectPlay8Server::Initialize" : "IDirectPlay8Client::Initialize");
    if (!O)
        RET(E_FAIL_, 4);
    if (O->S)
        RET(DPNERR_ALREADYINITIALIZED, 4);
    if (!A32(2))
        RET(E_POINTER_, 4);
    auto S = std::make_shared<Session>(O->bServer, A32(0), A32(2), A32(1));
    if (!S->Start())
        RET(E_FAIL_, 4);
    O->S = S;
    RET(DPN_OK, 4);
}
void o_EnumServiceProviders()   // (this, sp, application, buffer, &size, &count, flags)
{
    Trace("IDirectPlay8::EnumServiceProviders");
    RET(EnumProviders(A32(1), A32(3), A32(4), A32(5)), 7);
}
void o_Close()   // (this, flags)
{
    Obj* O = GetObj(A32(0));
    Trace(O && O->bServer ? "IDirectPlay8Server::Close" : "IDirectPlay8Client::Close");
    if (!O || !O->S)
        RET(DPNERR_UNINITIALIZED, 2);
    CloseSession(O);
    RET(DPN_OK, 2);
}
void o_ReturnBuffer()   // (this, handle, flags)
{
    Trace("IDirectPlay8::ReturnBuffer");
    const auto It = g_Buffers.find(A32(1));
    if (It == g_Buffers.end())
        RET(DPNERR_INVALIDHANDLE, 3);
    GFree(It->second);
    g_Buffers.erase(It);
    RET(DPN_OK, 3);
}
void o_GetCaps()   // (this, caps, flags)
{
    Trace("IDirectPlay8::GetCaps");
    Obj* O = GetObj(A32(0));
    if (!O || !A32(1))
        RET(E_POINTER_, 3);
    for (uint32_t I = 1; I < 5 && 4 * (I + 1) <= R32(A32(1)); I++)
        W32(A32(1) + 4 * I, O->Caps[I]);
    RET(DPN_OK, 3);
}
void o_SetCaps()
{
    Trace("IDirectPlay8::SetCaps");
    Obj* O = GetObj(A32(0));
    if (!O || !A32(1))
        RET(E_POINTER_, 3);
    for (uint32_t I = 1; I < 5 && 4 * (I + 1) <= R32(A32(1)); I++)
        O->Caps[I] = R32(A32(1) + 4 * I);
    RET(DPN_OK, 3);
}
void o_GetSPCaps()   // (this, sp, caps, flags)
{
    Trace("IDirectPlay8::GetSPCaps");
    Obj* O = GetObj(A32(0));
    if (!A32(1) || RGuid(A32(1)) != SP_TCPIP)
        RET(DPNERR_DOESNOTEXIST, 4);
    if (!O || !A32(2))
        RET(E_POINTER_, 4);
    const uint32_t C = A32(2);
    const uint32_t V[9] = {R32(C), 0x7 /* DPNSRV, broadcast, all adapters */, O->SpThreads, 5, 1500, 1500, kMaxEnumResponse, 1,
                           O->SpBuffer};
    for (uint32_t I = 1; I < 9 && 4 * (I + 1) <= R32(C); I++)
        W32(C + 4 * I, V[I]);
    RET(DPN_OK, 4);
}
void o_SetSPCaps()
{
    Trace("IDirectPlay8::SetSPCaps");
    Obj* O = GetObj(A32(0));
    if (!A32(1) || RGuid(A32(1)) != SP_TCPIP)
        RET(DPNERR_DOESNOTEXIST, 4);
    if (!O || !A32(2))
        RET(E_POINTER_, 4);
    if (R32(A32(2)) >= 12)
        O->SpThreads = R32(A32(2) + 8);
    if (R32(A32(2)) >= 36)
        O->SpBuffer = R32(A32(2) + 32);
    RET(DPN_OK, 4);
}
void o_RegisterLobby()   // (this, handle, lobbied application, flags): no lobby here
{
    Trace("IDirectPlay8::RegisterLobby (no lobby: ignored)");
    RET(DPN_OK, 4);
}
// SetClientInfo / SetServerInfo: (this, info, context, &handle, flags)
uint32_t SetInfo(Obj* O, bool& bAsync)
{
    bAsync = false;
    if (!O || !A32(1))
        return E_POINTER_;
    const uint32_t I = A32(1), Flags = R32(I + 4);
    if (Flags & INFO_NAME)
    {
        O->InfoName = RWStr(R32(I + 8));
        O->bInfoName = R32(I + 8) != 0;
    }
    if (Flags & INFO_DATA)
        O->InfoData = RBytes(R32(I + 12), R32(I + 16));
    bAsync = !(A32(4) & OP_SYNC) && O->S;
    return DPN_OK;
}

// ---- IDirectPlay8Client
void c_EnumHosts()   // (this, appdesc, host, device, data, size, count, interval, timeout, context, &handle, flags)
{
    Trace("IDirectPlay8Client::EnumHosts");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 12);
    auto E = std::make_unique<EnumOp>();
    if (A32(1))
    {
        E->App = RGuid(A32(1) + 24);
        E->bApp = !E->App.IsZero();
    }
    const HostPort Hp = A32(2) ? ReadHostPort(A32(2)) : HostPort();
    E->Host = Hp.Host;
    E->Port = Hp.Port;
    E->bPort = Hp.bPort;
    const HostPort Dev = A32(3) ? ReadHostPort(A32(3)) : HostPort();
    E->Data = RBytes(A32(4), A32(5));
    E->Count = A32(6) ? A32(6) : 5;
    E->Interval = A32(7) ? A32(7) : 1500;
    E->Timeout = A32(8) ? A32(8) : 1500;
    E->Ctx = A32(9);
    E->Handle = NewHandle();
    E->bNoBroadcast = (A32(11) & ENUMHOSTS_NOBROADCASTFALLBACK) != 0;
    E->bSync = (A32(11) & OP_SYNC) != 0;
    if (S->Sock < 0)
    {
        uint16_t P = 0;
        const int Fd = OpenUdp(Dev.bPort ? Dev.Port : 0, kFirstPort, kLastPort, P);
        if (Fd < 0)
            RET(DPNERR_INVALIDDEVICEADDRESS, 12);
        S->Port = P;
        S->Sock = Fd;
    }
    const uint32_t H = E->Handle;
    const bool bSync = E->bSync;
    if (A32(10) && !bSync)
        W32(A32(10), H);
    if (bSync)
        S->ExpectSync(H);
    {
        std::lock_guard<std::mutex> L(S->Mu);
        S->LiveEnums.insert(H);
    }
    EnumOp* Raw = E.release();
    Session* P = S.get();
    S->Post([P, Raw] { P->StartEnum(Raw); });
    if (bSync && !S->OnThread())
    {
        const uint32_t R = S->WaitFinished(H);
        RET(R, 12);
    }
    RET(DPNSUCCESS_PENDING, 12);
}
void c_CancelAsyncOperation()   // (this, handle, flags)
{
    Trace("IDirectPlay8Client::CancelAsyncOperation");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 3);
    const uint32_t H = A32(1), Flags = A32(2);
    if (H)
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (!S->LiveEnums.count(H) && !(S->CS == Session::CState::Connecting && S->ConnectHandle == H))
            RET(DPNERR_INVALIDHANDLE, 3);
    }
    Session* P = S.get();
    S->Post([P, H, Flags] { P->Cancel(H, Flags); });
    RET(DPN_OK, 3);
}
void c_Connect()   // (this, appdesc, host, device, security, credentials, data, size, context, &handle, flags)
{
    Trace("IDirectPlay8Client::Connect");
    Obj* O = GetObj(A32(0));
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 11);
    if (!A32(1) || !A32(2))
        RET(E_POINTER_, 11);
    const HostPort Hp = ReadHostPort(A32(2));
    if (Hp.Host.empty())
        RET(DPNERR_INVALIDHOSTADDRESS, 11);
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (S->CS == Session::CState::Connected)
            RET(DPNERR_ALREADYCONNECTED, 11);
        if (S->CS == Session::CState::Connecting)
            RET(DPNERR_CONNECTING, 11);
    }
    if (S->Sock < 0)
    {
        const HostPort Dev = A32(3) ? ReadHostPort(A32(3)) : HostPort();
        uint16_t P = 0;
        const int Fd = OpenUdp(Dev.bPort ? Dev.Port : 0, kFirstPort, kLastPort, P);
        if (Fd < 0)
            RET(DPNERR_INVALIDDEVICEADDRESS, 11);
        S->Port = P;
        S->Sock = Fd;
    }
    FConnectRequest Req;
    Req.Application = RGuid(A32(1) + 24);
    Req.Instance = RGuid(A32(1) + 8);
    if (const uint32_t Pw = R32(A32(1) + 52))
    {
        Req.Password = RWStr(Pw);
        Req.bHasPassword = true;
    }
    Req.Name = O->InfoName;
    Req.PlayerData = O->InfoData;
    Req.ConnectData = RBytes(A32(6), A32(7));
    Dump("client: the game's join data", Req.ConnectData.data(), Req.ConnectData.size());
    const uint32_t H = NewHandle();
    if (A32(9))
        W32(A32(9), H);
    const bool bSync = (A32(10) & OP_SYNC) != 0;
    if (bSync)
        S->ExpectSync(H);
    {
        std::lock_guard<std::mutex> L(S->Mu);
        S->CS = Session::CState::Connecting;
        S->ConnectHandle = H;
        S->ConnectCtx = A32(8);
    }
    Session* P = S.get();
    S->Post([P, Req, Hp] { P->StartConnect(Req, Hp); });
    if (bSync && !S->OnThread())
    {
        const uint32_t R = S->WaitFinished(H);
        RET(R, 11);
    }
    RET(DPNSUCCESS_PENDING, 11);
}
void c_Send()   // (this, buffers, count, timeout, context, &handle, flags)
{
    Trace("IDirectPlay8Client::Send");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 7);
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (S->CS != Session::CState::Connected)
            RET(DPNERR_NOCONNECTION, 7);
    }
    FBytes Data = Gather(A32(1), A32(2));
    if (Data.empty())
        RET(E_INVALIDARG_, 7);
    const uint32_t Flags = A32(6);
    auto* Op = new SendOp;
    Op->Handle = NewHandle();
    Op->Ctx = A32(4);
    Op->bNotify = !(Flags & (SEND_NOCOMPLETE | OP_SYNC));
    Op->Start = NowMs();
    if (A32(5))
        W32(A32(5), Op->Handle);
    const uint32_t H = Op->Handle;
    const bool bSync = (Flags & OP_SYNC) != 0;
    if (bSync)
        S->ExpectSync(H);
    Session* P = S.get();
    S->Post([P, Op, Flags, Data = std::move(Data)] { P->DoSend(Op, Flags, Data); });
    if (bSync && !S->OnThread())
    {
        const uint32_t R = S->WaitFinished(H);
        RET(R, 7);
    }
    RET(DPNSUCCESS_PENDING, 7);
}
void c_GetSendQueueInfo()   // (this, &messages, &bytes, flags)
{
    Trace("IDirectPlay8Client::GetSendQueueInfo");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    std::lock_guard<std::mutex> L(S->Mu);
    if (S->CS != Session::CState::Connected)
        RET(DPNERR_NOCONNECTION, 4);
    if (A32(1))
        W32(A32(1), S->CQMsgs);
    if (A32(2))
        W32(A32(2), S->CQBytes);
    RET(DPN_OK, 4);
}
void c_GetApplicationDesc()   // (this, buffer, &size, flags)
{
    Trace("IDirectPlay8Client::GetApplicationDesc");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    DescView D;
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (S->CS != Session::CState::Connected)
            RET(DPNERR_NOCONNECTION, 4);
        const FSendConnectInfo& I = S->Info;
        D.Flags = I.Flags, D.Max = I.MaxPlayers, D.Cur = I.CurrentPlayers;
        D.Instance = I.Instance, D.Application = I.Application;
        D.Name = I.SessionName, D.Password = I.Password, D.bPassword = I.bHasPassword;
        D.Reserved = I.Reserved, D.AppReserved = I.ApplicationReserved;
    }
    RET(PackDesc(A32(1), A32(2), D), 4);
}
void c_SetClientInfo()
{
    Trace("IDirectPlay8Client::SetClientInfo");
    Obj* O = GetObj(A32(0));
    bool bAsync;
    const uint32_t Hr = SetInfo(O, bAsync);
    if (Hr != DPN_OK || !bAsync)
        RET(Hr, 5);
    // Kept for the next Connect; DPNet sends no info update to a server already joined.
    const uint32_t H = NewHandle(), Ctx = A32(2);
    if (A32(3))
        W32(A32(3), H);
    Session* P = O->S.get();
    O->S->Post([P, H, Ctx] { P->AsyncComplete(H, Ctx, DPN_OK); });
    RET(DPNSUCCESS_PENDING, 5);
}
void c_GetServerInfo()   // (this, info, &size, flags)
{
    Trace("IDirectPlay8Client::GetServerInfo");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    std::u16string Name;
    bool bName = false;
    FBytes Data;
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (S->CS != Session::CState::Connected)
            RET(DPNERR_NOCONNECTION, 4);
        for (const FNameTableEntry& E : S->Info.Entries)
            if (E.Flags & EntryFlags::Server)
                Name = E.Name, bName = E.bHasName, Data = E.Data;
    }
    RET(PackPlayer(A32(1), A32(2), Name, bName, Data, PLAYER_HOST), 4);
}
void c_GetServerAddress()   // (this, &address, flags)
{
    Trace("IDirectPlay8Client::GetServerAddress");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 3);
    if (!A32(1))
        RET(E_POINTER_, 3);
    FAddress A;
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (S->CS != Session::CState::Connected)
            RET(DPNERR_NOCONNECTION, 3);
        A = S->HostAddr;
    }
    W32(A32(1), NewAddr(TcpipAddr(A)));
    RET(DPN_OK, 3);
}
void c_GetConnectionInfo()   // (this, info, flags)
{
    Trace("IDirectPlay8Client::GetConnectionInfo");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 3);
    if (!A32(1))
        RET(E_POINTER_, 3);
    std::lock_guard<std::mutex> L(S->Mu);
    if (S->CS != Session::CState::Connected)
        RET(DPNERR_NOCONNECTION, 3);
    PackConnection(A32(1), S->CStats);
    RET(DPN_OK, 3);
}

// ---- IDirectPlay8Server
void s_CancelAsyncOperation()   // (this, handle, flags): sends cannot be taken back
{
    Trace("IDirectPlay8Server::CancelAsyncOperation");
    RET(Sess(A32(0)) ? DPN_OK : DPNERR_UNINITIALIZED, 3);
}
void s_GetSendQueueInfo()   // (this, dpnid, &messages, &bytes, flags)
{
    Trace("IDirectPlay8Server::GetSendQueueInfo");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 5);
    std::lock_guard<std::mutex> L(S->Mu);
    const auto It = S->Players.find(A32(1));
    if (It == S->Players.end() || It->second->bLocal)
        RET(DPNERR_INVALIDPLAYER, 5);
    if (A32(2))
        W32(A32(2), It->second->QMsgs);
    if (A32(3))
        W32(A32(3), It->second->QBytes);
    RET(DPN_OK, 5);
}
void s_GetApplicationDesc()   // (this, buffer, &size, flags)
{
    Trace("IDirectPlay8Server::GetApplicationDesc");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    DescView D;
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (!S->bHosting)
            RET(DPNERR_NOCONNECTION, 4);
        const FAppDesc& A = S->Desc;
        D.Flags = A.Flags, D.Max = A.MaxPlayers, D.Cur = (uint32_t)S->Players.size();
        D.Instance = A.Instance, D.Application = A.Application, D.Name = A.SessionName;
        D.bPassword = (A.Flags & SessionFlags::RequirePassword) != 0;
        D.Password = A.Password;
        D.AppReserved = A.ApplicationReserved;
    }
    RET(PackDesc(A32(1), A32(2), D), 4);
}
void s_SetServerInfo()   // (this, info, context, &handle, flags)
{
    Trace("IDirectPlay8Server::SetServerInfo");
    Obj* O = GetObj(A32(0));
    bool bAsync;
    const uint32_t Hr = SetInfo(O, bAsync);
    if (Hr != DPN_OK)
        RET(Hr, 5);
    if (O->S)
    {
        Session* P = O->S.get();
        const std::u16string Name = O->InfoName;
        const bool bName = O->bInfoName;
        const FBytes Data = O->InfoData;
        O->S->Post([P, Name, bName, Data] {
            if (P->Srv)
                P->Srv->SetServerInfo(Name, bName, Data);
        });
    }
    if (!bAsync)
        RET(DPN_OK, 5);
    const uint32_t H = NewHandle(), Ctx = A32(2);
    if (A32(3))
        W32(A32(3), H);
    Session* P = O->S.get();
    O->S->Post([P, H, Ctx] { P->AsyncComplete(H, Ctx, DPN_OK); });
    RET(DPNSUCCESS_PENDING, 5);
}
void s_GetClientInfo()   // (this, dpnid, info, &size, flags)
{
    Trace("IDirectPlay8Server::GetClientInfo");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 5);
    std::u16string Name;
    bool bName;
    FBytes Data;
    {
        std::lock_guard<std::mutex> L(S->Mu);
        const auto It = S->Players.find(A32(1));
        // The server's own player is not a client: Microsoft's DirectPlay answers DPNERR_INVALIDPLAYER for it (measured).
        // Dungeon Siege asks this on every DPN_MSGID_CREATE_PLAYER and takes whoever has client info for a remote
        // machine, so answering here made a host its own client: it sent itself every call and threw joining players out.
        if (It == S->Players.end() || It->second->bLocal)
            RET(DPNERR_INVALIDPLAYER, 5);
        const PlayerRec& P = *It->second;
        Name = P.Name, bName = P.bName, Data = P.Data;
    }
    RET(PackPlayer(A32(2), A32(3), Name, bName, Data, 0), 5);
}
void s_GetClientAddress()   // (this, dpnid, &address, flags)
{
    Trace("IDirectPlay8Server::GetClientAddress");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    if (!A32(2))
        RET(E_POINTER_, 4);
    FAddress A;
    {
        std::lock_guard<std::mutex> L(S->Mu);
        const auto It = S->Players.find(A32(1));
        if (It == S->Players.end() || It->second->bLocal)
            RET(DPNERR_INVALIDPLAYER, 4);
        A = It->second->Address;
    }
    W32(A32(2), NewAddr(TcpipAddr(A)));
    RET(DPN_OK, 4);
}
void s_GetLocalHostAddresses()   // (this, addresses[], &count, flags)
{
    Trace("IDirectPlay8Server::GetLocalHostAddresses");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    if (!A32(2))
        RET(E_POINTER_, 4);
    auto Ips = LocalIpv4();
    if (Ips.empty())
        Ips.push_back({127, 0, 0, 1});
    if (!A32(1) || R32(A32(2)) < Ips.size())
    {
        W32(A32(2), (uint32_t)Ips.size());
        RET(DPNERR_BUFFERTOOSMALL, 4);
    }
    for (size_t I = 0; I < Ips.size(); I++)
        W32(A32(1) + 4 * (uint32_t)I, NewAddr(TcpipAddr(FAddress::Ipv4(Ips[I][0], Ips[I][1], Ips[I][2], Ips[I][3], S->Port))));
    W32(A32(2), (uint32_t)Ips.size());
    RET(DPN_OK, 4);
}
void s_SetApplicationDesc()   // (this, appdesc, flags)
{
    Trace("IDirectPlay8Server::SetApplicationDesc");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 3);
    if (!A32(1))
        RET(E_POINTER_, 3);
    FAppDesc D = ReadDesc(A32(1));
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (!S->bHosting)
            RET(DPNERR_NOCONNECTION, 3);
        D.Flags |= SessionFlags::ClientServer;
        D.Application = S->Desc.Application;
        D.Instance = S->Desc.Instance;
        S->Desc = D;
    }
    Session* P = S.get();
    S->Post([P, D] {
        if (P->Srv)
            P->Srv->SetApplicationDesc(D);
    });
    RET(DPN_OK, 3);
}
void s_Host()   // (this, appdesc, devices[], count, security, credentials, player context, flags)
{
    Trace("IDirectPlay8Server::Host");
    Obj* O = GetObj(A32(0));
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 8);
    if (!A32(1))
        RET(E_POINTER_, 8);
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (S->bHosting)
            RET(DPNERR_ALREADYCONNECTED, 8);
    }
    FAppDesc D = ReadDesc(A32(1));
    D.Flags |= SessionFlags::ClientServer;
    if (!(D.Flags & SessionFlags::RequirePassword))
        D.Password.clear();
    uint32_t Want = 0;
    if (A32(2) && A32(3))
    {
        const HostPort Dev = ReadHostPort(R32(A32(2)));
        if (Dev.bPort)
            Want = Dev.Port;
    }
    if (S->Sock < 0)
    {
        uint16_t P = 0;
        const int Fd = OpenUdp(Want, kFirstPort, kLastPort, P);
        if (Fd < 0)
        {
            LOG("server: no free UDP port%s\n", Want ? " (the one asked for is taken)" : " in 2302-2400");
            RET(DPNERR_INVALIDDEVICEADDRESS, 8);
        }
        S->Port = P;
        S->Sock = Fd;
    }
    if (!(D.Flags & SessionFlags::NoDpnSvr) && S->SvrSock < 0)
    {
        uint16_t P = 0;
        const int Fd = OpenUdp(kDpnsvrPort, 0, 0, P);
        if (Fd >= 0)
            S->SvrSock = Fd;
        else
            LOG("server: DPNSVR's port 6073 is taken; players who type this host's address must add :%u\n", (unsigned)S->Port);
    }
    if (D.Instance.IsZero())   // a version 4 GUID, as DPNet would make
    {
        const uint32_t W[4] = {arc4random(), arc4random(), arc4random(), arc4random()};
        memcpy(&D.Instance, W, 16);
        D.Instance.Data3 = (uint16_t)((D.Instance.Data3 & 0x0FFF) | 0x4000);
        D.Instance.Data4[0] = (uint8_t)((D.Instance.Data4[0] & 0x3F) | 0x80);
    }
    auto Srv = std::make_unique<FServer>(*S, *S);
    Srv->SetServerInfo(O->InfoName, O->bInfoName, O->InfoData);
    S->HostPlayerCtx = A32(6);
    {
        std::lock_guard<std::mutex> L(S->Mu);
        S->Desc = D;
        S->bHosting = true;
    }
    // Host makes the server's own player, the game hearing of it before Host returns; what its
    // handler queues meanwhile runs once the network thread has the server.
    S->Hold();
    const bool bOk = Srv->Host(D, NowMs(), ((uint64_t)arc4random() << 32) | arc4random());
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (bOk)
            S->Desc = Srv->GetApplicationDesc();
        else
            S->bHosting = false, S->Players.clear(), S->LocalDpnid = 0;
    }
    FServer* Raw = bOk ? Srv.release() : nullptr;
    Session* P = S.get();
    S->Publish([P, Raw] {
        if (Raw)
            P->Srv.reset(Raw);
    });
    if (!bOk)
        RET(E_FAIL_, 8);
    std::string Ips;
    for (auto& Ip : LocalIpv4())
        Ips += (Ips.empty() ? "" : ", ") + std::to_string(Ip[0]) + "." + std::to_string(Ip[1]) + "." + std::to_string(Ip[2]) + "." +
               std::to_string(Ip[3]);
    LOG("server: hosting \"%s\" on UDP port %u%s; this machine is %s\n", Narrow(D.SessionName).c_str(), (unsigned)S->Port,
        S->SvrSock >= 0 ? " (and DPNSVR's 6073)" : "", Ips.empty() ? "offline" : Ips.c_str());
    RET(DPN_OK, 8);
}
void s_SendTo()   // (this, dpnid, buffers, count, timeout, context, &handle, flags)
{
    Trace("IDirectPlay8Server::SendTo");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 8);
    const uint32_t To = A32(1), Flags = A32(7);
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (!S->bHosting)
            RET(DPNERR_NOCONNECTION, 8);
        if (To && To != S->LocalDpnid && !S->Players.count(To))
            RET(DPNERR_INVALIDPLAYER, 8);
    }
    FBytes Data = Gather(A32(2), A32(3));
    if (Data.empty())
        RET(E_INVALIDARG_, 8);
    auto* Op = new SendOp;
    Op->Handle = NewHandle();
    Op->Ctx = A32(5);
    Op->bNotify = !(Flags & (SEND_NOCOMPLETE | OP_SYNC));
    Op->Start = NowMs();
    if (A32(6))
        W32(A32(6), Op->Handle);
    const uint32_t H = Op->Handle;
    const bool bSync = (Flags & OP_SYNC) != 0;
    if (bSync)
        S->ExpectSync(H);
    Session* P = S.get();
    S->Post([P, Op, To, Flags, Data = std::move(Data)] { P->DoSendTo(Op, To, Flags, Data); });
    if (bSync && !S->OnThread())
    {
        const uint32_t R = S->WaitFinished(H);
        RET(R, 8);
    }
    RET(DPNSUCCESS_PENDING, 8);
}
void s_Group(const char* Method, int Argc)
{
    Trace(Method);
    RET(DPNERR_UNSUPPORTED, Argc);
}
void s_CreateGroup() { s_Group("IDirectPlay8Server::CreateGroup: groups are not supported", 6); }
void s_DestroyGroup() { s_Group("IDirectPlay8Server::DestroyGroup: groups are not supported", 5); }
void s_AddPlayerToGroup() { s_Group("IDirectPlay8Server::AddPlayerToGroup: groups are not supported", 6); }
void s_RemovePlayerFromGroup() { s_Group("IDirectPlay8Server::RemovePlayerFromGroup: groups are not supported", 6); }
void s_SetGroupInfo() { s_Group("IDirectPlay8Server::SetGroupInfo: groups are not supported", 6); }
void s_GetGroupInfo() { s_Group("IDirectPlay8Server::GetGroupInfo: groups are not supported", 5); }
void s_EnumGroupMembers() { s_Group("IDirectPlay8Server::EnumGroupMembers: groups are not supported", 5); }
void s_GetGroupContext() { s_Group("IDirectPlay8Server::GetGroupContext: groups are not supported", 4); }
void s_EnumPlayersAndGroups()   // (this, dpnids[], &count, flags)
{
    Trace("IDirectPlay8Server::EnumPlayersAndGroups");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    if (!A32(2))
        RET(E_POINTER_, 4);
    std::vector<uint32_t> Ids;
    {
        std::lock_guard<std::mutex> L(S->Mu);
        if (A32(3) & ENUM_PLAYERS)
            for (auto& [Id, P] : S->Players)
                Ids.push_back(Id);
    }
    if (!A32(1) || R32(A32(2)) < Ids.size())
    {
        W32(A32(2), (uint32_t)Ids.size());
        RET(DPNERR_BUFFERTOOSMALL, 4);
    }
    for (size_t I = 0; I < Ids.size(); I++)
        W32(A32(1) + 4 * (uint32_t)I, Ids[I]);
    W32(A32(2), (uint32_t)Ids.size());
    RET(DPN_OK, 4);
}
void s_DestroyClient()   // (this, dpnid, data, size, flags)
{
    Trace("IDirectPlay8Server::DestroyClient");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 5);
    const uint32_t Id = A32(1);
    {
        std::lock_guard<std::mutex> L(S->Mu);
        const auto It = S->Players.find(Id);
        if (It == S->Players.end() || It->second->bLocal)
            RET(DPNERR_INVALIDPLAYER, 5);
    }
    const FBytes Data = RBytes(A32(2), A32(3));
    Session* P = S.get();
    S->Post([P, Id, Data] {
        if (P->Srv)
            P->Srv->DestroyClient(Id, Data.data(), Data.size(), NowMs());
    });
    RET(DPN_OK, 5);
}
void s_GetPlayerContext()   // (this, dpnid, &context, flags)
{
    Trace("IDirectPlay8Server::GetPlayerContext");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    if (!A32(2))
        RET(E_POINTER_, 4);
    std::lock_guard<std::mutex> L(S->Mu);
    const auto It = S->Players.find(A32(1));
    if (It == S->Players.end())
        RET(DPNERR_INVALIDPLAYER, 4);
    W32(A32(2), It->second->Ctx);
    RET(DPN_OK, 4);
}
void s_GetConnectionInfo()   // (this, dpnid, info, flags)
{
    Trace("IDirectPlay8Server::GetConnectionInfo");
    auto S = Sess(A32(0));
    if (!S)
        RET(DPNERR_UNINITIALIZED, 4);
    if (!A32(2))
        RET(E_POINTER_, 4);
    std::lock_guard<std::mutex> L(S->Mu);
    const auto It = S->Players.find(A32(1));
    if (It == S->Players.end() || It->second->bLocal)
        RET(DPNERR_INVALIDPLAYER, 4);
    PackConnection(A32(2), It->second->Stats);
    RET(DPN_OK, 4);
}

// ---------------------------------------------------------------- vtables, classes
void Vtables()
{
    if (g_VtAddr)
        return;
    static const win32hle_shim Address[] = {
        {"IDirectPlay8Address::QueryInterface", a_QueryInterface}, {"IDirectPlay8Address::AddRef", a_AddRef},
        {"IDirectPlay8Address::Release", a_Release}, {"IDirectPlay8Address::BuildFromURLW", a_BuildFromURLW},
        {"IDirectPlay8Address::BuildFromURLA", a_BuildFromURLA}, {"IDirectPlay8Address::Duplicate", a_Duplicate},
        {"IDirectPlay8Address::SetEqual", a_SetEqual}, {"IDirectPlay8Address::IsEqual", a_IsEqual},
        {"IDirectPlay8Address::Clear", a_Clear}, {"IDirectPlay8Address::GetURLW", a_GetURLW},
        {"IDirectPlay8Address::GetURLA", a_GetURLA}, {"IDirectPlay8Address::GetSP", a_GetSP},
        {"IDirectPlay8Address::GetUserData", a_GetUserData}, {"IDirectPlay8Address::SetSP", a_SetSP},
        {"IDirectPlay8Address::SetUserData", a_SetUserData}, {"IDirectPlay8Address::GetNumComponents", a_GetNumComponents},
        {"IDirectPlay8Address::GetComponentByName", a_GetComponentByName},
        {"IDirectPlay8Address::GetComponentByIndex", a_GetComponentByIndex},
        {"IDirectPlay8Address::AddComponent", a_AddComponent}, {"IDirectPlay8Address::GetDevice", a_GetDevice},
        {"IDirectPlay8Address::SetDevice", a_SetDevice}, {"IDirectPlay8Address::BuildFromDPADDRESS", a_BuildFromDPADDRESS},
        {nullptr, nullptr}};
    static const win32hle_shim Client[] = {
        {"IDirectPlay8Client::QueryInterface", o_QueryInterface}, {"IDirectPlay8Client::AddRef", o_AddRef},
        {"IDirectPlay8Client::Release", o_Release}, {"IDirectPlay8Client::Initialize", o_Initialize},
        {"IDirectPlay8Client::EnumServiceProviders", o_EnumServiceProviders}, {"IDirectPlay8Client::EnumHosts", c_EnumHosts},
        {"IDirectPlay8Client::CancelAsyncOperation", c_CancelAsyncOperation}, {"IDirectPlay8Client::Connect", c_Connect},
        {"IDirectPlay8Client::Send", c_Send}, {"IDirectPlay8Client::GetSendQueueInfo", c_GetSendQueueInfo},
        {"IDirectPlay8Client::GetApplicationDesc", c_GetApplicationDesc}, {"IDirectPlay8Client::SetClientInfo", c_SetClientInfo},
        {"IDirectPlay8Client::GetServerInfo", c_GetServerInfo}, {"IDirectPlay8Client::GetServerAddress", c_GetServerAddress},
        {"IDirectPlay8Client::Close", o_Close}, {"IDirectPlay8Client::ReturnBuffer", o_ReturnBuffer},
        {"IDirectPlay8Client::GetCaps", o_GetCaps}, {"IDirectPlay8Client::SetCaps", o_SetCaps},
        {"IDirectPlay8Client::SetSPCaps", o_SetSPCaps}, {"IDirectPlay8Client::GetSPCaps", o_GetSPCaps},
        {"IDirectPlay8Client::GetConnectionInfo", c_GetConnectionInfo}, {"IDirectPlay8Client::RegisterLobby", o_RegisterLobby},
        {nullptr, nullptr}};
    static const win32hle_shim Server[] = {
        {"IDirectPlay8Server::QueryInterface", o_QueryInterface}, {"IDirectPlay8Server::AddRef", o_AddRef},
        {"IDirectPlay8Server::Release", o_Release}, {"IDirectPlay8Server::Initialize", o_Initialize},
        {"IDirectPlay8Server::EnumServiceProviders", o_EnumServiceProviders},
        {"IDirectPlay8Server::CancelAsyncOperation", s_CancelAsyncOperation},
        {"IDirectPlay8Server::GetSendQueueInfo", s_GetSendQueueInfo}, {"IDirectPlay8Server::GetApplicationDesc", s_GetApplicationDesc},
        {"IDirectPlay8Server::SetServerInfo", s_SetServerInfo}, {"IDirectPlay8Server::GetClientInfo", s_GetClientInfo},
        {"IDirectPlay8Server::GetClientAddress", s_GetClientAddress},
        {"IDirectPlay8Server::GetLocalHostAddresses", s_GetLocalHostAddresses},
        {"IDirectPlay8Server::SetApplicationDesc", s_SetApplicationDesc}, {"IDirectPlay8Server::Host", s_Host},
        {"IDirectPlay8Server::SendTo", s_SendTo}, {"IDirectPlay8Server::CreateGroup", s_CreateGroup},
        {"IDirectPlay8Server::DestroyGroup", s_DestroyGroup}, {"IDirectPlay8Server::AddPlayerToGroup", s_AddPlayerToGroup},
        {"IDirectPlay8Server::RemovePlayerFromGroup", s_RemovePlayerFromGroup},
        {"IDirectPlay8Server::SetGroupInfo", s_SetGroupInfo}, {"IDirectPlay8Server::GetGroupInfo", s_GetGroupInfo},
        {"IDirectPlay8Server::EnumPlayersAndGroups", s_EnumPlayersAndGroups},
        {"IDirectPlay8Server::EnumGroupMembers", s_EnumGroupMembers}, {"IDirectPlay8Server::Close", o_Close},
        {"IDirectPlay8Server::DestroyClient", s_DestroyClient}, {"IDirectPlay8Server::ReturnBuffer", o_ReturnBuffer},
        {"IDirectPlay8Server::GetPlayerContext", s_GetPlayerContext}, {"IDirectPlay8Server::GetGroupContext", s_GetGroupContext},
        {"IDirectPlay8Server::GetCaps", o_GetCaps}, {"IDirectPlay8Server::SetCaps", o_SetCaps},
        {"IDirectPlay8Server::SetSPCaps", o_SetSPCaps}, {"IDirectPlay8Server::GetSPCaps", o_GetSPCaps},
        {"IDirectPlay8Server::GetConnectionInfo", s_GetConnectionInfo}, {"IDirectPlay8Server::RegisterLobby", o_RegisterLobby},
        {nullptr, nullptr}};
    g_VtAddr = hle_com_vtable(Address);
    g_VtClient = hle_com_vtable(Client);
    g_VtServer = hle_com_vtable(Server);
}
uint32_t MakeObj(bool bServer, uint32_t* Out)
{
    Vtables();
    const uint32_t O = hle_com_new(bServer ? g_VtServer : g_VtClient, 12);
    auto* St = new Obj;
    St->bServer = bServer;
    g_Obj[O] = St;
    *Out = O;
    return DPN_OK;
}
uint32_t CreateClient(const uint8_t*, uint32_t* Out)
{
    Trace("CoCreateInstance(CLSID_DirectPlay8Client)");
    return MakeObj(false, Out);
}
uint32_t CreateServer(const uint8_t*, uint32_t* Out)
{
    Trace("CoCreateInstance(CLSID_DirectPlay8Server)");
    return MakeObj(true, Out);
}
uint32_t CreateAddress(const uint8_t*, uint32_t* Out)
{
    Vtables();
    *Out = NewAddr(Addr());
    return DPN_OK;
}
uint32_t CreatePeer(const uint8_t*, uint32_t* Out)
{
    Trace("CoCreateInstance(CLSID_DirectPlay8Peer): peer-to-peer sessions are not supported yet");
    *Out = 0;
    return REGDB_E_CLASSNOTREG_;
}
} // namespace

// Called once at start-up (host.c): DirectPlay 8's classes for CoCreateInstance.
extern "C" void hle_dplay8_register_com(void)
{
    hle_com_register_class(reinterpret_cast<const uint8_t*>(&CLSID_Client), CreateClient);
    hle_com_register_class(reinterpret_cast<const uint8_t*>(&CLSID_Server), CreateServer);
    hle_com_register_class(reinterpret_cast<const uint8_t*>(&CLSID_Address), CreateAddress);
    hle_com_register_class(reinterpret_cast<const uint8_t*>(&CLSID_Peer), CreatePeer);
}
