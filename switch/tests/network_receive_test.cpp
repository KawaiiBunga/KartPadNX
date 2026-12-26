// Host test: a blocking stream receive must sleep the guest thread until the server answers, as on a
// console (Retro WFC login failed with 20100 whenever the reply took longer than 250 ms). Runs the real
// socket code of the staged runtime against a server on localhost; only the guest OS around it is fake.
// The scheduler fixture follows upstream WiiCompiled's network_receive_tests.cpp (GPL-3.0).
#include <netdb.h>
int lookups, lookupsToFail, lookupError;
int CountedLookup(const char* node, const char* service, const addrinfo* hints, addrinfo** results) {
    return ++lookups <= lookupsToFail ? lookupError : getaddrinfo(node, service, hints, results);
}
#define getaddrinfo CountedLookup
#include "hle/net/network_deferred.cpp"  // for the pending-receive list
#undef getaddrinfo

#include <csignal>
#include <poll.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <tuple>

using namespace NetworkHle;
using NetworkDeferredContract::StartDisposition;

// Behind std::chrono::steady_clock, so that a test can let time pass faster.
int clockSpeed = 1;
extern "C" int clock_gettime(clockid_t id, timespec* now) noexcept {
    const int result = static_cast<int>(syscall(SYS_clock_gettime, id, now));
    const int64_t time = (now->tv_sec * 1000000000LL + now->tv_nsec) * clockSpeed;
    *now = {time / 1000000000, time % 1000000000};
    return result;
}

namespace {
constexpr uint32_t kBase = 0x80000000u, kIn = kBase + 0x1000u, kVectors = kBase + 0x1100u, kThread = kBase + 0x2000u,
                   kQueue = kBase + 0x3000u, kData = kBase + 0x4000u, kFrom = kBase + 0x5000u;
int wakeups = 0;
std::vector<int32_t> callbacks;

void Check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) std::exit(1);
}
}  // namespace

// The guest OS and the parts of the runtime these paths don't reach.
bool Memory::Contains(uint32_t address, size_t length) {
    return address >= kBase && address - kBase + length <= 0x10000u;
}
uint8_t* Memory::GetPointer(uint32_t address, size_t) { return MKW_FLAT_GUEST_BASE + address; }
uint64_t MemoryInline::Read64Slow(uint32_t a) { return uint64_t(Read32Slow(a)) << 32 | Read32Slow(a + 4); }
bool Fiber::GuestFiberManager::IsTerminated(uint32_t) { return false; }
void ShowRuntimeFatalPopup(std::string_view, std::string_view) noexcept { std::abort(); }
void OS_HLE_WakeupThreadNoReschedule(CpuContext*, uint32_t) {
    ++wakeups;
    Memory::Write16(kThread + 0x2C8u, 1);
}
void NandQueueIosCallback(uint32_t, int32_t result, uint32_t) { callbacks.push_back(result); }
namespace NetworkHle {
void ClearSslSessionsForSocket(uint32_t) {}
NasSslWriteAction PreparePlainNasTcpWrite(WiiSocket&, const uint8_t*, uint32_t, std::vector<uint8_t>&) {
    return NasSslWriteAction::PassThrough;
}
int32_t HandleKdIoctl(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return -1; }
int32_t HandleKdTimeIoctl(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return -1; }
int32_t HandleKdIoctlv(uint32_t, const std::vector<IoVector>&, const std::vector<IoVector>&) { return -1; }
int32_t HandleNcdIoctlv(uint32_t, const std::vector<IoVector>&, const std::vector<IoVector>&) { return -1; }
int32_t HandleSslIoctlv(uint32_t, const std::vector<IoVector>&, const std::vector<IoVector>&) { return -1; }
}  // namespace NetworkHle

namespace {
uint32_t ipTop;

int32_t Ioctl(uint32_t cmd, std::initializer_list<uint32_t> in) {
    uint32_t at = kIn;
    for (uint32_t word : in) {
        Memory::Write32(at, word);
        at += 4;
    }
    return Network_HLE_Ioctl(ipTop, cmd, kIn, at - kIn, 0, 0);
}

void Pump() {
    static CpuContext cpu{};
    Network_HLE_ProcessCompletions(&cpu);
}

// Puts the fake guest thread to sleep on the queue, as OSSleepThread does.
void Sleep() {
    Memory::Write16(kThread + 0x2C8u, 4);
    Memory::Write32(kThread + 0x2DCu, kQueue);
    Memory::Write32(kThread + 0x2E0u, 0);
    Memory::Write32(kThread + 0x2E4u, 0);
    Memory::Write32(kQueue, kThread);
    Memory::Write32(kQueue + 4u, kThread);
}

struct Connection {
    uint32_t guest;
    int server;
    Connection() {
        const int listener = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(address);
        bind(listener, reinterpret_cast<sockaddr*>(&address), length);
        listen(listener, 1);
        getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
        guest = Ioctl(IOCTL_SO_SOCKET, {2, 1, 0});
        Ioctl(IOCTL_SO_CONNECT, {guest, 1, 0x08020000u | ntohs(address.sin_port), INADDR_LOOPBACK});
        server = accept(listener, nullptr, nullptr);
        close(listener);
        g_sockets[guest].retryUntil = {};  // as after its first answer
        std::memset(Memory::GetPointer(kData, 64), 0xA5, 64);
        Memory::Write32(kBase + 0xE4u, kThread);
        wakeups = 0;
        callbacks.clear();
    }
    ~Connection() {
        close(server);
        Ioctl(IOCTL_SO_CLOSE, {guest});
        Pump();
        GetDeferredNetworkStore().syncResults.clear();
    }
    void Send(const std::string& text) const {
        send(server, text.data(), text.size(), 0);
        usleep(20000);
    }
};

struct Receive {
    bool async;
    NetworkDeferredContract::StartOutcome start;
    Receive(const auto& c, uint32_t flags = 0, bool async = false, bool from = false) : async(async) {
        Memory::Write32(kIn, c.guest);
        Memory::Write32(kIn + 4u, flags);
        const uint32_t vectors[] = {kIn, 8, kData, 64, from ? kFrom : 0, from ? 8u : 0u};
        for (uint32_t i = 0; i < 6; ++i) Memory::Write32(kVectors + i * 4u, vectors[i]);
        start = async ? Network_HLE_StartIoctlvAsync(ipTop, IOCTLV_SO_RECVFROM, 1, 2, kVectors, 0x1234, 0)
                      : Network_HLE_StartIoctlvSync(ipTop, IOCTLV_SO_RECVFROM, 1, 2, kVectors, kQueue);
        if (!async && start.disposition == StartDisposition::Started) Sleep();
    }
    bool Waiting() const {
        Pump();
        return start.disposition == StartDisposition::Started && wakeups == 0 && callbacks.empty() &&
               GetDeferredNetworkStore().pendingReceives.size() == 1;
    }
    bool Returned(int32_t expected) const {
        Pump();
        int32_t result = 12345;
        const bool once = async ? callbacks.size() == 1 : wakeups == 1 && Network_HLE_TakeSyncResult(start.token, &result);
        if (async && once) result = callbacks[0];
        return once && result == expected && GetDeferredNetworkStore().pendingReceives.empty();
    }
};

bool DataIs(const char* text) {
    return std::memcmp(Memory::GetPointer(kData, 64), text, std::strlen(text)) == 0 &&
           Memory::Read8(kData + std::strlen(text)) == 0xA5;
}

int32_t SendOne(uint32_t guest, uint32_t size = 1) {
    const uint32_t vectors[] = {kData, size, kIn, 0x24};
    for (uint32_t i = 0; i < 4; ++i) Memory::Write32(kVectors + i * 4u, vectors[i]);
    const uint32_t words[] = {guest, 0, 0};
    for (uint32_t i = 0; i < 3; ++i) Memory::Write32(kIn + i * 4u, words[i]);
    return Network_HLE_Ioctlv(ipTop, IOCTLV_SO_SENDTO, 2, 0, kVectors);
}

void Expire() { GetDeferredNetworkStore().pendingReceives.front().timeout = NetworkPollContract::Timeout::FromMilliseconds(0); }

// The game's side of a no-wait connection, as its GameSpy library makes it.
struct Client {
    uint32_t guest = Ioctl(IOCTL_SO_SOCKET, {2, 1, 0});
    int32_t started;
    explicit Client(uint16_t port, bool wait = false) {
        if (!wait) Ioctl(IOCTL_SO_FCNTL, {guest, 4, 4});
        started = wait ? 0 : Ioctl(IOCTL_SO_CONNECT, {guest, 1, 0x08020000u | port, INADDR_LOOPBACK});
    }
    ~Client() { Ioctl(IOCTL_SO_CLOSE, {guest}); }
    uint32_t Events() const {  // what SOPoll without a wait says: 1 readable, 8 writable, 0x40 hung up, ...
        const uint32_t descriptor[] = {guest, 9, 0xFFFFFFFFu};
        for (uint32_t i = 0; i < 3; ++i) Memory::Write32(kData + i * 4u, descriptor[i]);
        const int32_t ready = Network_HLE_Ioctl(ipTop, IOCTL_SO_POLL, kIn, 8, kData, 12);
        const uint32_t events = Memory::Read32(kData + 8u);
        Check(ready == (events ? 1 : 0), "the poll counts what it reports");
        return events;
    }
    int32_t Read() const {
        const uint32_t vectors[] = {kIn, 8, kData, 64, 0, 0};
        Memory::Write32(kIn, guest);
        Memory::Write32(kIn + 4u, 4);
        for (uint32_t i = 0; i < 6; ++i) Memory::Write32(kVectors + i * 4u, vectors[i]);
        std::memset(Memory::GetPointer(kData, 64), 0xA5, 64);
        return Network_HLE_Ioctlv(ipTop, IOCTLV_SO_RECVFROM, 1, 2, kVectors);
    }
    void Skip() const {  // to the next try: this one ends, and the wait after it
        pollfd running{g_sockets[guest].native, POLLOUT, 0};
        poll(&running, 1, 5000);
        Events();
        g_sockets[guest].retryAt -= std::chrono::seconds(1);
    }
};

int Listen(uint16_t port, int waiting = 4) {
    const int listener = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Check(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener, waiting) == 0, "listening");
    return listener;
}

std::string Receive1(int server) {
    char text[64];
    const auto got = recv(server, text, sizeof(text), MSG_DONTWAIT);
    return got > 0 ? std::string(text, got) : "";
}

void HangUp(int server, bool reset) {
    const linger now{reset, 0};
    setsockopt(server, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
    close(server);
    usleep(20000);
}

void Reconnects() {
    for (const bool reset : {false, true}) {
        std::printf("-- a login server that refuses, then %s, then answers\n", reset ? "resets the connection" : "hangs up");
        Client c(29900);
        Check(c.started == -SO_EINPROGRESS && c.Events() == 0, "a refused connection looks like a slow one");
        c.Skip();
        Check(c.Events() == 0 && c.Read() == -SO_EAGAIN && SendOne(c.guest) == -SO_EAGAIN && c.Events() == 0, "and still does on the next try");
        const int listener = Listen(29900);
        c.Skip();
        c.Events();
        int server = accept(listener, nullptr, nullptr);
        Check(c.Events() == 8, "then it connects");
        HangUp(server, reset);
        Check(c.Events() == 0 && c.Read() == -SO_EAGAIN, "the server hanging up without a word is hidden");
        Check(c.Events() == 0, "no new try within a second");
        c.Skip();
        c.Events();
        server = accept(listener, nullptr, nullptr);
        send(server, "hello", 5, 0);
        usleep(20000);
        Check(c.Events() == 9 && c.Read() == 5 && DataIs("hello"), "the third connection's greeting arrives");
        close(server);
        usleep(20000);
        Check(c.Events() != 0 && c.Read() == 0, "a hang-up after an answer is the game's to see");
        close(listener);
    }
    std::printf("-- a login server that takes the connection and says nothing\n");
    {
        const int listener = Listen(29900);
        Client c(29900);
        const int mute = accept(listener, nullptr, nullptr);
        Check(c.Events() == 8 && c.Read() == -SO_EAGAIN, "connected, no greeting yet");
        g_sockets[c.guest].quietSince -= std::chrono::milliseconds(900);
        Check(c.Read() == -SO_EAGAIN && c.Events() == 8, "a slow one gets a second");
        g_sockets[c.guest].quietSince -= std::chrono::milliseconds(200);
        Check(c.Read() == -SO_EAGAIN && c.Events() == 0, "then the game sees a connection still being made");
        const int server = accept(listener, nullptr, nullptr);
        char none;
        Check(c.Events() == 8 && recv(mute, &none, 1, 0) == 0, "a new one takes its place");
        g_sockets[c.guest].retries = 4;
        g_sockets[c.guest].quietSince -= std::chrono::milliseconds(2900);
        Check(c.Read() == -SO_EAGAIN && c.Events() == 8, "the fifth gets three");
        g_sockets[c.guest].quietSince -= std::chrono::seconds(60);
        g_sockets[c.guest].retryUntil = std::chrono::steady_clock::now();
        Check(c.Read() == -SO_EAGAIN && c.Events() == 8, "when the time is up the last one stays");
        send(server, "hello", 5, 0);
        usleep(20000);
        Check(c.Events() == 9 && c.Read() == 5 && DataIs("hello"), "and a late greeting still arrives");
        close(mute);
        close(server);
        close(listener);
    }
    std::printf("-- a search server that doesn't react to the connection at all\n");
    {
        const int listener = Listen(29901, 0);  // room for one: the next connections get no reply
        const Client first(29901), c(29901);
        usleep(20000);
        g_sockets[c.guest].quietSince -= std::chrono::milliseconds(900);
        Check(c.Events() == 0, "still connecting");
        close(accept(listener, nullptr, nullptr));
        g_sockets[c.guest].quietSince -= std::chrono::milliseconds(200);
        Check(c.Events() == 0 && c.Events() == 0, "after a second the game sees no difference");
        // At once: the first attempt would only ask again after a second.
        Check(poll(std::array{pollfd{listener, POLLIN, 0}}.data(), 1, 300) == 1, "but a new connection is made");
        const int server = accept(listener, nullptr, nullptr);
        send(server, "hello", 5, 0);
        usleep(20000);
        Check(c.Events() == 9 && c.Read() == 5 && DataIs("hello"), "and gets through");
        close(server);
        close(listener);
    }
    {
        constexpr int port = 29901;
        std::printf("-- a search server that takes the request and says nothing\n");
        {
            const int listener = Listen(port);
            Client c(port);
            const int mute = accept(listener, nullptr, nullptr);
            Check(c.Events() == 8, "connected");
            g_sockets[c.guest].quietSince -= std::chrono::seconds(60);  // the wait counts from the request
            std::memcpy(Memory::GetPointer(kData, 8), "request2", 8);
            Check(SendOne(c.guest, 8) == 8, "the request goes out");
            usleep(20000);
            Check(Receive1(mute) == "request2" && c.Read() == -SO_EAGAIN && c.Events() == 8, "and arrives, no answer yet");
            g_sockets[c.guest].quietSince -= std::chrono::milliseconds(1100);
            c.Read();  // the game only reads here, it doesn't poll
            c.Read();
            const int server = accept(listener, nullptr, nullptr);
            c.Read();
            usleep(20000);
            Check(Receive1(server) == "request2", "after a second a new connection gets the request");
            send(server, "found", 5, 0);
            usleep(20000);
            Check(c.Read() == 5 && DataIs("found"), "and its answer arrives");
            close(mute);
            close(server);
            close(listener);
        }
        std::printf("-- a search server that resets the connection before the request\n");
        {
            const int listener = Listen(port);
            Client c(port);
            Check(c.Events() == 8, "connected");
            HangUp(accept(listener, nullptr, nullptr), true);
            Check(SendOne(c.guest, 8) == -SO_EAGAIN, "the send sees a connection still being made");
            c.Skip();
            c.Events();
            const int server = accept(listener, nullptr, nullptr);
            Check(c.Events() == 8, "the next one connects");
            std::memcpy(Memory::GetPointer(kData, 8), "request0", 8);
            Check(SendOne(c.guest, 8) == 8, "the request goes out");
            usleep(20000);
            Check(Receive1(server) == "request0", "and arrives, once");
            close(server);
            close(listener);
        }
        for (const bool reset : {false, true}) {
            std::printf("-- a search server that %s on the request\n", reset ? "resets the connection" : "hangs up");
            const int listener = Listen(port);
            Client c(port);
            int server = accept(listener, nullptr, nullptr);
            Check(c.Events() == 8, "connected");
            std::memcpy(Memory::GetPointer(kData, 8), "request1", 8);
            Check(SendOne(c.guest, 8) == 8, "the request goes out");
            usleep(20000);
            Check(Receive1(server) == "request1", "and arrives");
            HangUp(server, reset);
            Check(c.Read() == -SO_EAGAIN && c.Events() == 0, "the hang-up is hidden");
            g_sockets[c.guest].retryAt -= std::chrono::seconds(1);
            c.Read();
            server = accept(listener, nullptr, nullptr);
            c.Read();  // the game only reads here, it doesn't poll
            c.Read();
            usleep(20000);
            Check(Receive1(server) == "request1", "the next connection gets the request, once");
            send(server, "found", 5, 0);
            usleep(20000);
            Check(c.Read() == 5 && DataIs("found"), "and its answer arrives");
            close(server);
            close(listener);
        }
    }
    std::printf("-- a web server that hangs up on a request\n");
    {
        const int listener = Listen(28080);
        Client c(28080);
        const int server = accept(listener, nullptr, nullptr);
        c.Events();
        g_sockets[c.guest].quietSince -= std::chrono::seconds(60);
        Check(c.Events() == 8 && SendOne(c.guest) == 1, "the request goes out, on the first connection however late");
        close(server);
        usleep(20000);
        Check(c.Events() != 0 && c.Read() <= 0 && c.Read() != -SO_EAGAIN, "it is not sent a second time");
        close(listener);
    }
    std::printf("-- a server that stays away\n");
    {
        Client c(29900);
        c.Skip();
        Check(c.Events() == 0, "retrying");
        g_sockets[c.guest].retryUntil = std::chrono::steady_clock::now();
        pollfd running{g_sockets[c.guest].native, POLLOUT, 0};
        poll(&running, 1, 5000);
        const uint32_t events = c.Events();
        const int32_t read = c.Read();
        Check(events != 0 && read <= 0 && read != -SO_EAGAIN, "the game learns of it when the time is up");
    }
    std::printf("-- the web login's waiting connect\n");
    for (const bool answers : {true, false}) {
        Client c(0, true);
        const uint32_t words[] = {c.guest, 1, 0x08020000u | 28080, INADDR_LOOPBACK};
        for (uint32_t i = 0; i < 4; ++i) Memory::Write32(kIn + i * 4u, words[i]);
        Memory::Write32(kBase + 0xE4u, kThread);
        wakeups = 0;
        const auto start = Network_HLE_StartIoctlSync(ipTop, IOCTL_SO_CONNECT, kIn, 16, 0, 0, kQueue);
        Check(start.disposition == StartDisposition::Started, "it waits while the server refuses");
        Sleep();
        Pump();
        Check(wakeups == 0, "still waiting");
        const int listener = answers ? Listen(28080) : -1;
        if (!answers) g_sockets[c.guest].retryUntil = std::chrono::steady_clock::now();
        c.Skip();
        Pump();
        usleep(20000);
        Pump();
        int32_t result = 12345;
        Check(wakeups == 1 && Network_HLE_TakeSyncResult(start.token, &result) && (answers ? result == 0 : result < 0),
              answers ? "and connects once it is back" : "or fails when the time is up");
        close(listener);
    }
}

void LookedUp(const char* name, uint32_t address) {
    DeferredDnsCompletion completion{};
    completion.work.kind = DeferredDnsKind::InetAton;
    completion.work.node = name;
    completion.work.outAddress = kData;
    completion.work.outSize = 4;
    completion.addresses.emplace_back().ipv4Address = address;
    Check(ApplyDeferredDnsCompletion(completion) == 1, name);
}

// The game's side of a waiting connection: its web library's and its room list's.
struct Waiter : Client {
    int listener;
    int server;
    explicit Waiter(uint16_t port) : Client(0, true), listener(Listen(port)) {
        const uint32_t words[] = {guest, 1, 0x08020000u | port, INADDR_LOOPBACK};
        for (uint32_t i = 0; i < 4; ++i) Memory::Write32(kIn + i * 4u, words[i]);
        Memory::Write32(kBase + 0xE4u, kThread);
        wakeups = 0;
        const auto start = Network_HLE_StartIoctlSync(ipTop, IOCTL_SO_CONNECT, kIn, 16, 0, 0, kQueue);
        Sleep();
        server = accept(listener, nullptr, nullptr);
        Pump();
        int32_t result = 12345;
        Check(wakeups == 1 && Network_HLE_TakeSyncResult(start.token, &result) && result == 0, "connected");
        wakeups = 0;
    }
    ~Waiter() {
        close(server);
        close(listener);
    }
    void Send(const std::string& text) const {
        std::memset(Memory::GetPointer(kData, 64), 0xA5, 64);
        std::memcpy(Memory::GetPointer(kData, 64), text.data(), text.size());
        Check(SendOne(guest, text.size()) == static_cast<int32_t>(text.size()), "a send that may wait is never refused");
        std::memset(Memory::GetPointer(kData, 64), 0xA5, 64);
        usleep(20000);
    }
    void Lose(bool reset) {
        HangUp(server, reset);
        server = -1;
    }
    void Next() {  // the next try is due, and the server takes it
        g_sockets[guest].retryAt -= std::chrono::seconds(1);
        Pump();
        const int before = server;
        server = accept(listener, nullptr, nullptr);
        close(before);
        Pump();
        usleep(20000);
    }
    void Answer() const {
        send(server, "found", 5, 0);
        usleep(20000);
    }
};

void WaitingRequests() {
    using namespace std::string_literals;
    const std::tuple<const char*, uint16_t, std::string, bool> requests[] = {
        {"web login", 28080, "POST /ac HTTP/1.1", true},
        {"room list request", 28910, "\0\x0c\0\1\3\0\0\0\0abc"s, true},
        {"friend info upload", 28080, "POST /SakeStorageServer HTTP/1.1", false},
        {"message to another player", 28910, "\0\x0c\2ipaddrport"s, false},
    };
    for (const auto& [name, port, text, twice] : requests) {
        for (const bool reset : {false, true}) {
            std::printf("-- a %s, the server %s\n", name, reset ? "resets the connection" : "hangs up");
            Waiter w(port);
            w.Lose(reset);
            w.Send(text.substr(0, 6));
            w.Send(text.substr(6));
            Receive r(w);
            Check(r.Waiting(), "before the request: the game waits");
            w.Next();
            Check(Receive1(w.server) == text, "the next connection gets all of it, once");
            Check(r.Waiting(), "no answer yet");
            w.Lose(reset);
            Expire();
            if (!twice) {
                Check(r.Returned(reset ? -SO_ECONNRESET : 0), "after the request: the game sees it, nothing is sent twice");
                continue;
            }
            Check(r.Waiting(), "after the request: the game waits, with its time starting over");
            w.Next();
            Check(Receive1(w.server) == text, "the next connection gets the request too");
            w.Answer();
            Check(r.Returned(5) && DataIs("found"), "and its answer arrives");
        }
        std::printf("-- a %s, the server says nothing\n", name);
        Waiter w(port);
        w.Send(text);
        Receive r(w);
        Check(r.Waiting() && Receive1(w.server) == text, "it arrives, no answer yet");
        g_sockets[w.guest].quietSince -= std::chrono::milliseconds(1100);
        Check(r.Waiting(), "a second later the game still waits");
        if (twice) {
            w.Next();
            Check(Receive1(w.server) == text, "a new connection gets the request");
        }
        w.Answer();
        Check(r.Returned(5) && DataIs("found"), "and its answer arrives");
        Check(poll(std::array{pollfd{w.listener, POLLIN, 0}}.data(), 1, 0) == 0, "no more connections than needed");
    }
    std::printf("-- a page on another host\n");
    {
        LookedUp("nas.play.rwfc.net", INADDR_LOOPBACK + 1);
        LookedUp("rwfc.net", INADDR_LOOPBACK);
        Client c(0, true);
        const uint32_t words[] = {c.guest, 1, 0x08020000u | 28080, INADDR_LOOPBACK};
        for (uint32_t i = 0; i < 4; ++i) Memory::Write32(kIn + i * 4u, words[i]);
        const auto start = Network_HLE_StartIoctlSync(ipTop, IOCTL_SO_CONNECT, kIn, 16, 0, 0, kQueue);
        Sleep();
        wakeups = 0;
        usleep(20000);
        Pump();
        int32_t result = 0;
        Check(wakeups == 1 && Network_HLE_TakeSyncResult(start.token, &result) && result < 0, "a refusal is the game's to see at once");
        Waiter w(28080);
        w.Send("POST /ac ");
        Receive r(w);
        Check(Receive1(w.server) == "POST /ac ", "a request arrives");
        w.Lose(false);
        Check(r.Returned(0), "and a hang-up on it is the game's to see too");
        LookedUp("NAS.play.rwfc.net", INADDR_LOOPBACK);
    }
    std::printf("-- the game cancels a request that is being repeated\n");
    Waiter w(28080);
    w.Send("POST /ac ");
    Receive r(w);
    w.Lose(false);
    Check(r.Waiting(), "it waits");
    Ioctl(IOCTL_SO_SHUTDOWN, {w.guest, 2});
    Check(r.Returned(0), "the wait ends");
    g_sockets[w.guest].retryAt -= std::chrono::seconds(1);
    w.Events();
    w.Events();
    Check(poll(std::array{pollfd{w.listener, POLLIN, 0}}.data(), 1, 50) == 0, "and nothing connects again");
}

// How often a server that never answers is asked, start to end.
void Unanswered() {
    clockSpeed = 10;
    using Seconds = std::chrono::duration<double>;
    const auto now = [] { return std::chrono::steady_clock::now(); };
    const auto connections = [](int listener, auto waiting) {
        std::vector<int> servers;
        while (waiting()) {
            if (poll(std::array{pollfd{listener, POLLIN, 0}}.data(), 1, 1) == 1) servers.push_back(accept(listener, nullptr, nullptr));
        }
        for (const int server : servers) close(server);
        return servers.size();
    };
    {
        auto start = now();
        Waiter w(28080);
        w.Send("POST /ac HTTP/1.1");
        Receive r(w);
        const auto more = connections(w.listener, [&] { return r.Waiting(); });
        const double took = Seconds(now() - start).count();
        std::printf("-- a web login that is never answered: %zu connections in %.1f s\n", 1 + more, took);
        Check(r.Returned(-SO_EAGAIN) && more == 6, "the game learns of it after seven connections");
        Check(took < 29, "soon enough to try again itself, which it doesn't after 30 s");
    }
    {
        const int listener = Listen(29900);
        const Client c(29900);
        const auto start = now();
        const auto all = connections(listener, [&] { return c.Read(), now() - start < Seconds(25); });
        std::printf("-- a login server that never greets: %zu connections\n", all);
        Check(all == 8, "it is asked eight times in 20 s");
        close(listener);
    }
}

void Lookups() {
    std::printf("-- name lookups\n");
    for (const auto& [failures, error, tries, found] : {std::tuple{2, EAI_AGAIN, 3, true}, {1, EAI_NONAME, 1, false}}) {
        lookups = 0;
        lookupsToFail = failures;
        lookupError = error;
        DeferredDnsWork work{};
        work.node = "127.0.0.1";
        const auto completion = ResolveDeferredDns(work);
        Check(lookups == tries && completion.addresses.empty() == !found,
              found ? "one lost on the way is asked again" : "a name that doesn't exist is not");
    }
}

}  // namespace

int main(int, char** argv) {
    mmap(MKW_FLAT_GUEST_BASE + kBase, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    ipTop = Network_HLE_OpenDevice("/dev/net/ip/top", 0);
    LookedUp("nas.play.rwfc.net", INADDR_LOOPBACK);
    const std::string_view part = argv[1];
    if (part != "receives") {
        part == "reconnects" ? Reconnects() : part == "waiting" ? WaitingRequests() : Unanswered();
        return 0;
    }

    std::printf("-- a thread woken before its answer\n");
    {
        Connection c;
        Receive r(c);
        Memory::Write16(kThread + 0x2C8u, 2);  // running and off the queue, as OSSleepThread leaves it
        for (const uint32_t at : {kThread + 0x2DCu, kQueue, kQueue + 4u}) Memory::Write32(at, 0);
        c.Send("late");
        Pump();
        int32_t result = 0;
        Check(Network_HLE_TakeSyncResult(r.start.token, &result) && result == 4 && DataIs("late"), "still gets it");
    }
    for (const bool async : {false, true}) {
        std::printf("-- %s\n", async ? "async" : "sync");
        {
            Connection c;
            Receive r(c, 0, async);
            Check(r.Waiting(), "an empty receive waits");
            usleep(600000);
            Check(r.Waiting() && DataIs(""), "still waiting after 600 ms");
            c.Send("HTTP/1.1 200 OK");
            Check(r.Returned(15) && DataIs("HTTP/1.1 200 OK"), "a late reply arrives");
        }
        {
            Connection c;
            c.Send("early");
            Receive r(c, 0, async);
            Check(r.start.disposition == StartDisposition::ImmediateResult && r.start.result == 5 && DataIs("early"),
                  "data already there returns at once");
        }
        {
            Connection c;
            Receive r(c, 0, async, true);
            Check(r.Waiting(), "a receive that asks for the sender's address waits too");
            c.Send("x");
            Check(r.Returned(1), "and gets its data");
        }
        {
            Connection c;
            Receive r(c, 0, async);
            Expire();
            Check(r.Returned(-SO_EAGAIN) && DataIs(""), "a silent server ends the wait at the time limit");
        }
        {
            Connection c;
            Receive r(c, 0, async);
            shutdown(c.server, SHUT_RDWR);
            usleep(20000);
            Check(r.Returned(0), "the server closing ends the stream");
        }
        {
            Connection c;
            Receive r(c, 0, async);
            const linger reset{1, 0};
            setsockopt(c.server, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
            close(c.server);
            usleep(20000);
            Check(r.Returned(-SO_ECONNRESET), "a reset connection reports the reset");
        }
        {
            Connection c;
            Receive r(c, 0, async);
            Ioctl(IOCTL_SO_SHUTDOWN, {c.guest, 1});
            Check(r.Waiting(), "closing only the sending half keeps the receive waiting");
            Ioctl(IOCTL_SO_SHUTDOWN, {c.guest, 2});
            Check(r.Returned(0), "the game cancelling ends the wait");
        }
        {
            Connection c;
            Receive r(c, 0, async);
            Ioctl(IOCTL_SO_CLOSE, {c.guest});
            Check(r.Returned(-SO_ENOTCONN), "closing the socket ends the wait");
        }
    }

    std::printf("-- never waits\n");
    Connection c;
    Check(Receive(c, 4).start.disposition == StartDisposition::NotApplicable &&
              Network_HLE_Ioctlv(ipTop, IOCTLV_SO_RECVFROM, 1, 2, kVectors) == -SO_EAGAIN,
          "a receive with the no-wait flag");
    Ioctl(IOCTL_SO_FCNTL, {c.guest, 4, 4});
    Check(Receive(c).start.disposition == StartDisposition::NotApplicable &&
              Network_HLE_Ioctlv(ipTop, IOCTLV_SO_RECVFROM, 1, 2, kVectors) == -SO_EAGAIN,
          "a receive on a no-wait socket");
    Check(Network_HLE_StartIoctlvSync(ipTop, IOCTLV_SO_RECVFROM, 0xFFFFFFFFu, 2, kVectors, kQueue).disposition ==
              StartDisposition::NotApplicable, "a malformed request");

    std::printf("-- sending after the server hung up\n");
    {
        std::signal(SIGPIPE, SIG_IGN);
        Connection d;
        Ioctl(IOCTL_SO_FCNTL, {d.guest, 4, 4});
        d.Send("last words");
        const linger reset{1, 0};
        setsockopt(d.server, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
        close(d.server);
        usleep(20000);
        Check(SendOne(d.guest) == -SO_EAGAIN, "its last message comes first");
        Receive(d, 4);
        Check(Network_HLE_Ioctlv(ipTop, IOCTLV_SO_RECVFROM, 1, 2, kVectors) == 10 && DataIs("last words"), "and is read");
        const int32_t lost = SendOne(d.guest);
        Check(lost < 0 && lost != -SO_EAGAIN, "then the loss is reported");
    }

    Lookups();

    std::printf("-- log (stderr)\n");
    c.Send("\\error\\\\err\\256\\fatal\\\\errmsg\\test refusal\\id\\1\\final\\");
    Receive(c, 4);
    Check(Network_HLE_Ioctlv(ipTop, IOCTLV_SO_RECVFROM, 1, 2, kVectors) > 0, "a refusal is read");
    shutdown(c.server, SHUT_RDWR);
    usleep(20000);
    Check(Network_HLE_Ioctlv(ipTop, IOCTLV_SO_RECVFROM, 1, 2, kVectors) == 0, "then the close");
    std::printf("all passed\n");
}
