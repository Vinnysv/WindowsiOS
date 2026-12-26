// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#include "../../host/gpu_link.h"
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace linkgpu {
// A single owner issues ordered commands. A short transfer, bad reply or
// timeout invalidates the connection, since replaying a draw is not safe.
class Client {
    using Clock = std::chrono::steady_clock;
    using Deadline = Clock::time_point;
#ifdef _WIN32
    using Socket = SOCKET;
    static constexpr Socket invalid = INVALID_SOCKET;
    static int error() { return WSAGetLastError(); }
    static bool interrupted(int e) { return e == WSAEINTR; }
    static bool pending(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
#else
    using Socket = int;
    static constexpr Socket invalid = -1;
    static int error() { return errno; }
    static bool interrupted(int e) { return e == EINTR; }
    static bool pending(int e) { return e == EWOULDBLOCK || e == EAGAIN || e == EINPROGRESS; }
#endif
    Socket socket_ = invalid;
    uint32_t sequence_ = 0;
    unsigned timeoutMs_ = 10000;
    uint32_t imageBytes_[GLINK_SLOTS]{}, stateBytes_[GLINK_SLOTS]{}, colorBytes_ = 0;

    void disconnect() noexcept {
        if (socket_ == invalid) return;
#ifdef _WIN32
        closesocket(socket_);
#else
        ::close(socket_);
#endif
        socket_ = invalid;
    }
    [[noreturn]] static void fail(const char* phase, int code) {
        throw std::runtime_error(std::string("Metal link ") + phase + " (" + std::to_string(code) + ")");
    }
    static int remaining(Deadline until) {
        auto ms = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now()).count();
        if (ms <= 0) throw std::runtime_error("Metal link timed out");
        return int(ms);
    }
    void wait(bool writing, Deadline until) {
        for (;;) {
            int ms = remaining(until);
#ifdef _WIN32
            fd_set ready, errors;
            FD_ZERO(&ready); FD_SET(socket_, &ready);
            FD_ZERO(&errors); FD_SET(socket_, &errors);
            timeval timeout{ms / 1000, (ms % 1000) * 1000};
            int n = ::select(0, writing ? nullptr : &ready, writing ? &ready : nullptr, &errors, &timeout);
#else
            pollfd p{socket_, short(writing ? POLLOUT : POLLIN), 0};
            int n = ::poll(&p, 1, ms);
#endif
            if (n > 0) return;
            if (n == 0) throw std::runtime_error("Metal link timed out");
            int e = error();
            if (!interrupted(e)) fail("wait", e);
        }
    }
    void connectTo(uint16_t testPort) {
        socket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (socket_ == invalid) fail("socket", error());
#ifdef _WIN32
        u_long nonblocking = 1;
        if (ioctlsocket(socket_, FIONBIO, &nonblocking)) fail("nonblocking", error());
#else
        int flags = fcntl(socket_, F_GETFL);
        if (flags < 0 || fcntl(socket_, F_SETFL, flags | O_NONBLOCK) < 0) fail("nonblocking", error());
#endif
        int one = 1;
        if (setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one)) fail("TCP_NODELAY", error());
#ifdef SO_NOSIGPIPE
        if (setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one)) fail("SO_NOSIGPIPE", error());
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(testPort ? testPort : GLINK_PORT);
        if (inet_pton(AF_INET, testPort ? "127.0.0.1" : GLINK_ADDR, &addr.sin_addr) != 1)
            throw std::runtime_error("Invalid Metal link address");
        if (::connect(socket_, (sockaddr*)&addr, sizeof addr)) {
            int e = error();
            if (!pending(e) && !interrupted(e)) fail("connect", e);
            wait(true, Clock::now() + std::chrono::seconds(4));
            int result = 0;
#ifdef _WIN32
            int size = sizeof result;
#else
            socklen_t size = sizeof result;
#endif
            if (getsockopt(socket_, SOL_SOCKET, SO_ERROR, (char*)&result, &size)) fail("connect status", error());
            if (result) fail("connect", result);
        }
    }
    // Send header and payload together, avoiding a second copy of uploads
    // and a second tiny packet for ordinary draw calls.
    void writeAll(const GLRequest& request, const void* data, Deadline until) {
        const char* header = reinterpret_cast<const char*>(&request);
        const char* payload = static_cast<const char*>(data);
        size_t head = sizeof request, body = request.bytes;
        while (head || body) {
            remaining(until);
#ifdef _WIN32
            WSABUF buffers[2] = {{ULONG(head), const_cast<char*>(header)}, {ULONG(body), const_cast<char*>(payload)}};
            DWORD sent = 0;
            int rc = WSASend(socket_, buffers + !head, unsigned(!!head + !!body), &sent, 0, nullptr, nullptr);
            int n = rc ? -1 : int(sent);
#else
            iovec buffers[2] = {{const_cast<char*>(header), head}, {const_cast<char*>(payload), body}};
            msghdr msg{};
            msg.msg_iov = buffers + !head;
            msg.msg_iovlen = !!head + !!body;
#ifdef MSG_NOSIGNAL
            auto n = sendmsg(socket_, &msg, MSG_NOSIGNAL);
#else
            auto n = sendmsg(socket_, &msg, 0);
#endif
#endif
            if (n < 0) {
                int e = error();
                if (pending(e)) wait(true, until);
                else if (!interrupted(e)) fail("send", e);
                continue;
            }
            if (!n) throw std::runtime_error("Metal link closed during send");
            size_t advance = size_t(n) < head ? size_t(n) : head;
            head -= advance; header += advance;
            if (size_t(n) > advance) {
                payload += size_t(n) - advance;
                body -= size_t(n) - advance;
            }
        }
    }
    void readAll(void* dst, size_t len, Deadline until) {
        auto p = static_cast<char*>(dst);
        while (len) {
            remaining(until);
            auto n = ::recv(socket_, p, int(len), 0);
            if (n < 0) {
                int e = error();
                if (pending(e)) wait(false, until);
                else if (!interrupted(e)) fail("receive", e);
                continue;
            }
            if (!n) throw std::runtime_error("Metal link closed during reply");
            p += n; len -= size_t(n);
        }
    }
    GLReply exchange(uint32_t op, uint32_t slot, uint32_t count, uint32_t flags,
                     const void* data, size_t bytes, std::vector<uint8_t>* output) {
        if (socket_ == invalid || sequence_ == UINT32_MAX) throw std::runtime_error("Metal link session ended");
        bool reading = op == GL_READ_COLOR || op == GL_READ_STATES || op == GL_READ_TEXTURE;
        bool batch = op == GL_DRAW || op == GL_DISPATCH || op == GL_UPLOAD;
        if (op < GL_HELLO || op > GL_HIDE || slot >= GLINK_SLOTS || bytes > GLINK_LIMIT ||
            (bytes && !data) || reading != bool(output) || (op == GL_HELLO && sequence_) ||
            (batch && (!count || count > GLINK_FRAMES)) ||
            (op == GL_DRAW && bytes < sizeof(GLPass)) || (op == GL_TEXTURE && bytes < sizeof(GLImage)))
            throw std::runtime_error("Invalid Metal link request");
        GLRequest request{GLINK_MAGIC, GLINK_VERSION, op, ++sequence_, uint32_t(bytes), slot, count, flags};
        try {
            auto until = Clock::now() + std::chrono::milliseconds(timeoutMs_);
            writeAll(request, data, until);
            GLReply reply{};
            readAll(&reply, sizeof reply, until);
            if (reply.magic != GLINK_MAGIC || reply.version != GLINK_VERSION || reply.sequence != sequence_ ||
                reply.bytes > GLINK_LIMIT || reply.reserved)
                throw std::runtime_error("Invalid Metal reply header");
            if (reply.status != GL_OK) fail("server status", int(reply.status));
            if (reply.completed != (batch ? count : 1u)) throw std::runtime_error("Incomplete Metal batch");
            if (output) {
                uint32_t expected = op == GL_READ_COLOR ? colorBytes_ :
                                    op == GL_READ_TEXTURE ? imageBytes_[slot] : stateBytes_[slot];
                if (!expected || reply.bytes != expected) throw std::runtime_error("Invalid Metal readback size");
                output->resize(expected);
                readAll(output->data(), expected, until);
            } else if (reply.bytes) throw std::runtime_error("Unexpected Metal reply payload");
            if (op == GL_DRAW) {
                GLPass pass; std::memcpy(&pass, data, sizeof pass);
                colorBytes_ = pass.width * pass.height * 4u;
            } else if (op == GL_TEXTURE) {
                GLImage image; std::memcpy(&image, data, sizeof image);
                imageBytes_[slot] = image.width * image.height * 4u;
            } else if (op == GL_STATES) stateBytes_[slot] = count * 16u;
            else if (op == GL_RELEASE) stateBytes_[slot] = imageBytes_[slot] = 0;
            return reply;
        } catch (...) {
            disconnect();
            throw;
        }
    }
public:
    // Supplying a nonzero port selects localhost for an isolated test.
    explicit Client(uint16_t loopbackPort = 0) {
#ifdef _WIN32
        WSADATA data{};
        int code = WSAStartup(MAKEWORD(2,2), &data);
        if (code) fail("Winsock startup", code);
#endif
        try {
            connectTo(loopbackPort);
            send(GL_HELLO);
        } catch (...) {
            disconnect();
#ifdef _WIN32
            WSACleanup();
#endif
            throw;
        }
    }
    ~Client() {
        disconnect();
#ifdef _WIN32
        WSACleanup();
#endif
    }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    void set_timeout(unsigned milliseconds) {
        if (!milliseconds || milliseconds > 60000) throw std::runtime_error("Invalid Metal link deadline");
        timeoutMs_ = milliseconds;
    }
    GLReply send(uint32_t op, uint32_t slot=0, uint32_t count=0, uint32_t flags=0,
                 const void* data=nullptr, size_t bytes=0) {
        return exchange(op, slot, count, flags, data, bytes, nullptr);
    }
    std::vector<uint8_t> read(uint32_t op, uint32_t slot=0) {
        std::vector<uint8_t> data;
        exchange(op, slot, 0, 0, nullptr, 0, &data);
        return data;
    }
};
} // namespace linkgpu
