#include "net/Connection.h"

#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")

namespace od {

namespace {

// Bounds a single connect attempt so an unreachable iPad (SYN black-hole ~20s)
// fails fast — keeps reconnect snappy and Stop()/Disconnect from hanging.
constexpr int kConnectTimeoutMs = 3000;

bool ConnectWithTimeout(SOCKET s, const sockaddr* addr, int addrlen, int timeoutMs)
{
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    bool ok = false;
    int r = ::connect(s, addr, addrlen);
    if (r == 0) {
        ok = true;
    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        WSAPOLLFD pfd{};
        pfd.fd = s;
        pfd.events = POLLWRNORM;
        if (WSAPoll(&pfd, 1, timeoutMs) > 0 && (pfd.revents & POLLWRNORM) != 0) {
            int soErr = 0;
            int len = sizeof(soErr);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len) == 0 && soErr == 0)
                ok = true;
        }
    }

    u_long blocking = 0;
    ioctlsocket(s, FIONBIO, &blocking); // rest of the code uses blocking recv/send
    return ok;
}

} // namespace

Connection::~Connection()
{
    Close();
}

Connection::Connection(Connection&& other) noexcept
    : socket_(other.socket_), sendMutex_(std::move(other.sendMutex_))
{
    other.socket_ = INVALID_SOCKET;
}

Connection& Connection::operator=(Connection&& other) noexcept
{
    if (this != &other) {
        Close();
        socket_ = other.socket_;
        sendMutex_ = std::move(other.sendMutex_);
        other.socket_ = INVALID_SOCKET;
    }
    return *this;
}

std::optional<Connection> Connection::Connect(const std::string& ip, uint16_t port)
{
    return ConnectHosts({ip}, port);
}

std::optional<Connection> Connection::ConnectHosts(const std::vector<std::string>& hosts, uint16_t port)
{
    struct Candidate {
        sockaddr_storage addr{};
        int len = 0;
    };
    std::vector<Candidate> candidates;
    std::vector<std::string> keys;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    for (const std::string& host : hosts) {
        if (host.empty())
            continue;
        addrinfo* result = nullptr;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &result) != 0 || result == nullptr)
            continue;
        for (addrinfo* p = result; p != nullptr; p = p->ai_next) {
            char num[128] = {};
            if (getnameinfo(p->ai_addr, static_cast<socklen_t>(p->ai_addrlen), num, sizeof(num), nullptr, 0,
                            NI_NUMERICHOST) != 0)
                continue;
            bool dup = false;
            for (const std::string& k : keys)
                if (k == num) {
                    dup = true;
                    break;
                }
            if (dup || p->ai_addrlen > static_cast<int>(sizeof(sockaddr_storage)))
                continue;
            Candidate c;
            std::memcpy(&c.addr, p->ai_addr, p->ai_addrlen);
            c.len = static_cast<int>(p->ai_addrlen);
            keys.push_back(num);
            candidates.push_back(c);
        }
        freeaddrinfo(result);
    }

    if (candidates.empty())
        return std::nullopt;

    std::vector<SOCKET> sockets(candidates.size(), INVALID_SOCKET);
    std::vector<WSAPOLLFD> pfds(candidates.size());
    SOCKET winner = INVALID_SOCKET;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(kConnectTimeoutMs);

    for (size_t i = 0; i < candidates.size(); ++i) {
        SOCKET s = socket(AF_INET6 == candidates[i].addr.ss_family ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET)
            continue;
        u_long nonBlocking = 1;
        ioctlsocket(s, FIONBIO, &nonBlocking);
        const int r = ::connect(s, reinterpret_cast<sockaddr*>(&candidates[i].addr), candidates[i].len);
        if (r == 0 || (r != 0 && WSAGetLastError() == WSAEWOULDBLOCK)) {
            sockets[i] = s;
            pfds[i].fd = s;
            pfds[i].events = POLLWRNORM;
            pfds[i].revents = 0;
        } else {
            closesocket(s);
        }
    }

    while (winner == INVALID_SOCKET && GetTickCount64() < deadline) {
        int count = 0;
        for (size_t i = 0; i < sockets.size(); ++i)
            if (sockets[i] != INVALID_SOCKET)
                ++count;
        if (count == 0)
            break;

        const ULONGLONG now = GetTickCount64();
        const int remain = now < deadline ? static_cast<int>(deadline - now) : 0;
        const int rc = WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), remain);
        if (rc < 0 && WSAGetLastError() != WSAEINTR)
            break;

        for (size_t i = 0; i < sockets.size(); ++i) {
            if (sockets[i] == INVALID_SOCKET || (pfds[i].revents & (POLLWRNORM | POLLERR | POLLHUP)) == 0)
                continue;
            int soErr = 0;
            int len = sizeof(soErr);
            if (getsockopt(sockets[i], SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len) == 0 && soErr == 0) {
                winner = sockets[i];
                sockets[i] = INVALID_SOCKET;
                break;
            }
            // This candidate failed; stop polling it (others may still win).
            pfds[i].fd = INVALID_SOCKET;
            pfds[i].revents = 0;
            closesocket(sockets[i]);
            sockets[i] = INVALID_SOCKET;
        }
        if (rc == 0)
            break; // poll timed out
    }

    for (SOCKET s : sockets)
        if (s != INVALID_SOCKET)
            closesocket(s);

    if (winner == INVALID_SOCKET)
        return std::nullopt;

    u_long blocking = 0;
    ioctlsocket(winner, FIONBIO, &blocking);
    BOOL noDelay = TRUE;
    setsockopt(winner, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

    return Connection(winner);
}

void Connection::SetRecvTimeoutMs(int timeoutMs) const
{
    if (socket_ == INVALID_SOCKET)
        return;
    DWORD ms = timeoutMs > 0 ? static_cast<DWORD>(timeoutMs) : 0;
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
}

std::string Connection::PeerHost() const
{
    if (socket_ == INVALID_SOCKET)
        return {};
    sockaddr_storage ss{};
    int len = sizeof(ss);
    if (getpeername(socket_, reinterpret_cast<sockaddr*>(&ss), &len) != 0)
        return {};
    char num[128] = {};
    if (getnameinfo(reinterpret_cast<sockaddr*>(&ss), static_cast<socklen_t>(len), num, sizeof(num), nullptr, 0,
                    NI_NUMERICHOST) != 0)
        return {};
    return std::string(num);
}

std::optional<Connection> Connection::FromSocket(SOCKET s)
{
    if (s == INVALID_SOCKET)
        return std::nullopt;
    BOOL noDelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
    return Connection(s);
}

bool Connection::WaitWritable(int timeoutMs)
{
    if (!IsValid())
        return false;

    WSAPOLLFD pfd{};
    pfd.fd = socket_;
    pfd.events = POLLWRNORM;
    int r = WSAPoll(&pfd, 1, timeoutMs);
    return r > 0 && (pfd.revents & POLLWRNORM) != 0;
}

bool Connection::ReadExact(uint8_t* buffer, size_t size)
{
    size_t total = 0;
    while (total < size) {
        int n = recv(socket_, reinterpret_cast<char*>(buffer + total), static_cast<int>(size - total), 0);
        if (n <= 0)
            return false;
        total += static_cast<size_t>(n);
    }
    return true;
}

bool Connection::WriteExact(const uint8_t* buffer, size_t size)
{
    size_t total = 0;
    while (total < size) {
        int n = send(socket_, reinterpret_cast<const char*>(buffer + total), static_cast<int>(size - total), 0);
        if (n <= 0)
            return false;
        total += static_cast<size_t>(n);
    }
    return true;
}

std::optional<std::vector<uint8_t>> Connection::ReadFrame()
{
    if (!IsValid())
        return std::nullopt;

    uint8_t lenBytes[4];
    if (!ReadExact(lenBytes, sizeof(lenBytes)))
        return std::nullopt;

    uint32_t len = (static_cast<uint32_t>(lenBytes[0]) << 24) |
                    (static_cast<uint32_t>(lenBytes[1]) << 16) |
                    (static_cast<uint32_t>(lenBytes[2]) << 8) |
                    static_cast<uint32_t>(lenBytes[3]);

    // The iPad only ever sends us small control JSON (hello/touch/scroll/kf,
    // all < 32 KB per spec §3). A length larger than this cap means a corrupt
    // or desynced stream — refuse it rather than attempt a multi-GB allocation
    // from an attacker/garbage-controlled 32-bit length.
    constexpr uint32_t kMaxInboundFrame = 1u << 20; // 1 MiB, generous
    if (len > kMaxInboundFrame)
        return std::nullopt;

    std::vector<uint8_t> payload(len);
    if (len > 0 && !ReadExact(payload.data(), len))
        return std::nullopt;

    return payload;
}

bool Connection::SendFrame(const uint8_t* data, uint32_t size)
{
    if (!IsValid() || !sendMutex_)
        return false;
    std::lock_guard<std::mutex> lock(*sendMutex_);

    uint8_t lenBytes[4] = {
        static_cast<uint8_t>((size >> 24) & 0xFF),
        static_cast<uint8_t>((size >> 16) & 0xFF),
        static_cast<uint8_t>((size >> 8) & 0xFF),
        static_cast<uint8_t>(size & 0xFF),
    };

    // C1: header + payload leave in ONE WSASend. With TCP_NODELAY set, two
    // send() calls still push the 4-byte prefix out as its own segment and the
    // receiver's framer waits for the rest of the AU - tens of milliseconds of
    // tail latency on every frame, worst on small control messages. WSASend
    // with two buffers is a single syscall, no copy of the (large) video AU.
    WSABUF bufs[2];
    bufs[0].buf = reinterpret_cast<CHAR*>(lenBytes);
    bufs[0].len = static_cast<ULONG>(sizeof(lenBytes));
    bufs[1].buf = reinterpret_cast<CHAR*>(const_cast<uint8_t*>(data));
    bufs[1].len = static_cast<ULONG>(size);

    DWORD sent = 0;
    if (WSASend(socket_, bufs, size > 0 ? 2 : 1, &sent, 0, nullptr, nullptr) == SOCKET_ERROR)
        return false;

    const size_t want = sizeof(lenBytes) + static_cast<size_t>(size);
    size_t total = sent;
    if (total >= want)
        return true;

    // Partial write (only possible once the peer's window filled up): finish
    // the remainder with plain blocking sends, still whole-frame on the wire.
    if (total < sizeof(lenBytes)) {
        if (!WriteExact(lenBytes + total, sizeof(lenBytes) - total))
            return false;
        total = sizeof(lenBytes);
    }
    return WriteExact(data + (total - sizeof(lenBytes)), want - total);
}

void Connection::Close()
{
    if (socket_ != INVALID_SOCKET) {
        closesocket(socket_);
        socket_ = INVALID_SOCKET;
    }
}

} // namespace od
