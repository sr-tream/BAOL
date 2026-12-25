// Test fixtures: generated WAV files, committed compressed fixtures and a tiny
// local HTTP server used by the network stream tests.
#pragma once

// M_PI is a POSIX extension, not standard C++: MinGW and MSVC do not define it
// unless _USE_MATH_DEFINES is set before <cmath>, so provide it once here.
#if !defined(M_PI)
#define M_PI 3.14159265358979323846
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

namespace fixtures
{

inline void WriteLe16(std::vector<uint8_t>& out, uint16_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

inline void WriteLe32(std::vector<uint8_t>& out, uint32_t value)
{
    for (int i = 0; i < 4; ++i)
    {
        out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
    }
}

inline void WriteTag(std::vector<uint8_t>& out, const char* tag)
{
    out.insert(out.end(), tag, tag + 4);
}

// 16-bit PCM WAV, interleaved, with a sine tone.
inline std::vector<uint8_t> MakeWav(uint32_t rate = 44100,
                                    uint16_t chans = 1,
                                    double seconds = 0.5,
                                    double toneHz = 440.0,
                                    double amplitude = 0.5)
{
    const auto frames = static_cast<uint32_t>(seconds * rate);
    const uint32_t dataBytes = frames * chans * sizeof(int16_t);

    std::vector<uint8_t> out;
    out.reserve(44 + dataBytes);
    WriteTag(out, "RIFF");
    WriteLe32(out, 36 + dataBytes);
    WriteTag(out, "WAVE");
    WriteTag(out, "fmt ");
    WriteLe32(out, 16);
    WriteLe16(out, 1);  // PCM
    WriteLe16(out, chans);
    WriteLe32(out, rate);
    WriteLe32(out, rate * chans * sizeof(int16_t));
    WriteLe16(out, static_cast<uint16_t>(chans * sizeof(int16_t)));
    WriteLe16(out, 16);
    WriteTag(out, "data");
    WriteLe32(out, dataBytes);

    for (uint32_t i = 0; i < frames; ++i)
    {
        const double t = static_cast<double>(i) / static_cast<double>(rate);
        const auto sample = static_cast<int16_t>(
            amplitude * 32767.0 * std::sin(2.0 * M_PI * toneHz * t));
        for (uint16_t c = 0; c < chans; ++c)
        {
            const int16_t value = (c % 2 == 0) ? sample : static_cast<int16_t>(-sample);
            out.push_back(static_cast<uint8_t>(value & 0xFF));
            out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
        }
    }
    return out;
}

inline std::vector<uint8_t> MakeRamp(size_t samples, uint32_t chans = 1)
{
    std::vector<uint8_t> out;
    out.reserve(samples * chans * sizeof(int16_t));
    for (size_t i = 0; i < samples; ++i)
    {
        const auto value = static_cast<int16_t>((i * 64) % 30000 - 15000);
        for (uint32_t c = 0; c < chans; ++c)
        {
            out.push_back(static_cast<uint8_t>(value & 0xFF));
            out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Minimal HTTP server: serves one body on every request, optionally in chunks
// with a delay to exercise progressive download behaviour.
// ---------------------------------------------------------------------------
class HttpServer
{
public:
    HttpServer() = default;
    ~HttpServer() { Stop(); }

    void SetBody(std::vector<uint8_t> body) { _body = std::move(body); }
    void SetContentType(std::string type) { _contentType = std::move(type); }
    void SetHeader(std::string name, std::string value) { _extraHeaders.push_back({std::move(name), std::move(value)}); }
    // Delay between chunks; 0 sends the whole body at once.
    void SetChunkDelay(std::chrono::milliseconds delay) { _chunkDelay = delay; }
    void SetChunkSize(size_t size) { _chunkSize = size == 0 ? 0 : size; }
    // When set, only `bytes` of the body are sent while Content-Length still
    // declares the full size: a truncated transfer.
    void SetTruncateAt(size_t bytes) { _truncateAt = bytes; }
    // Leaves Content-Length out: the body ends when the connection closes.
    void OmitContentLength() { _omitLength = true; }
    // Hold the response open after a prefix until the test releases the body.
    void PauseAfter(size_t bytes) { _pauseAfter = bytes; }
    void ReleaseBody()
    {
        {
            std::lock_guard lock(_bodyMutex);
            _bodyReleased = true;
        }
        _bodyCv.notify_all();
    }

    bool Start()
    {
#if defined(_WIN32)
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
#else
        // A cancelled download closes the socket while the server is still
        // writing; without this the whole test process dies with SIGPIPE.
        std::signal(SIGPIPE, SIG_IGN);
#endif
        _listen = ::socket(AF_INET, SOCK_STREAM, 0);
        if (_listen == kInvalidSocket)
        {
            return false;
        }
        int reuse = 1;
#if defined(_WIN32)
        setsockopt(_listen, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#else
        setsockopt(_listen, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (::bind(_listen, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
        {
            return false;
        }
        socklen_t length = sizeof(address);
        if (::getsockname(_listen, reinterpret_cast<sockaddr*>(&address), &length) != 0)
        {
            return false;
        }
        _port = ntohs(address.sin_port);
        if (::listen(_listen, 16) != 0)
        {
            return false;
        }
        _stop = false;
        _thread = std::thread([this] { AcceptLoop(); });
        return true;
    }

    void Stop()
    {
        if (_stop.exchange(true))
        {
            return;
        }
        ReleaseBody();
        // The accept loop polls with a short timeout, so setting the stop flag is
        // enough to make it exit; the descriptor stays valid until the thread is
        // joined (it reads _listen on its own thread).
        if (_thread.joinable())
        {
            _thread.join();
        }
        if (_listen != kInvalidSocket)
        {
#if defined(_WIN32)
            ::closesocket(_listen);
#else
            ::close(_listen);
#endif
            _listen = kInvalidSocket;
        }
        std::vector<std::thread> workers;
        {
            std::lock_guard<std::mutex> lock(_workersMutex);
            workers.swap(_workers);
        }
        for (auto& worker : workers)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
    }

    uint16_t Port() const { return _port; }
    std::string Url(const std::string& path = "/audio.wav") const
    {
        return "http://127.0.0.1:" + std::to_string(_port) + path;
    }
    std::atomic<int> Requests{0};

private:
    void AcceptLoop()
    {
        while (!_stop.load())
        {
            // shutdown() does not wake accept() on a listening socket, so poll
            // with a short timeout instead: Stop() then only has to set the flag
            // and join.
#if !defined(_WIN32)
            if (_listen >= FD_SETSIZE)
            {
                // select() cannot watch descriptors beyond fd_set's capacity.
                return;
            }
#endif
            fd_set set;
            FD_ZERO(&set);
            FD_SET(_listen, &set);
            timeval timeout{};
            timeout.tv_usec = 100 * 1000;  // 100 ms
            const int ready = ::select(static_cast<int>(_listen) + 1, &set, nullptr, nullptr, &timeout);
            if (_stop.load())
            {
                return;
            }
            if (ready <= 0)
            {
                continue;
            }
            SocketHandle client = ::accept(_listen, nullptr, nullptr);
            if (client == kInvalidSocket)
            {
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(_workersMutex);
                _workers.emplace_back([this, client] { Serve(client); });
            }
        }
    }

    void Serve(SocketHandle client)
    {
        char request[2048];
        const auto received = ::recv(client, request, sizeof(request) - 1, 0);
        if (received <= 0)
        {
            Close(client);
            return;
        }
        Requests.fetch_add(1);

        const size_t declaredSize = _body.size();
        const size_t bodySize = _truncateAt > 0 ? std::min(_truncateAt, _body.size()) : _body.size();
        std::string header = "HTTP/1.1 200 OK\r\n";
        header += "Content-Type: " + _contentType + "\r\n";
        if (!_omitLength)
        {
            header += "Content-Length: " + std::to_string(declaredSize) + "\r\n";
        }
        header += "Connection: close\r\n";
        for (const auto& extra : _extraHeaders)
        {
            header += extra.first + ": " + extra.second + "\r\n";
        }
        header += "\r\n";
#if defined(_WIN32)
        ::send(client, header.data(), static_cast<int>(header.size()), 0);
#else
        ::send(client, header.data(), static_cast<int>(header.size()), MSG_NOSIGNAL);
#endif

        const size_t chunk = _chunkSize == 0 ? bodySize : _chunkSize;
        size_t sent = 0;
        while (sent < bodySize && !_stop.load())
        {
            if (_pauseAfter != 0 && sent == _pauseAfter)
            {
                std::unique_lock lock(_bodyMutex);
                _bodyCv.wait(lock, [this] { return _bodyReleased; });
                if (_stop.load())
                {
                    break;
                }
            }
            size_t amount = std::min(chunk, bodySize - sent);
            if (sent < _pauseAfter)
            {
                amount = std::min(amount, _pauseAfter - sent);
            }
#if defined(_WIN32)
            const int written = ::send(client, reinterpret_cast<const char*>(_body.data() + sent),
                                       static_cast<int>(amount), 0);
#else
            const int written = ::send(client, reinterpret_cast<const char*>(_body.data() + sent),
                                       static_cast<int>(amount), MSG_NOSIGNAL);
#endif
            if (written <= 0)
            {
                break;
            }
            sent += static_cast<size_t>(written);
            if (_chunkDelay.count() > 0)
            {
                std::this_thread::sleep_for(_chunkDelay);
            }
        }
        Close(client);
    }

    static void Close(SocketHandle client)
    {
#if defined(_WIN32)
        ::closesocket(client);
#else
        ::shutdown(client, SHUT_RDWR);
        ::close(client);
#endif
    }

    SocketHandle _listen = kInvalidSocket;
    uint16_t _port = 0;
    std::atomic<bool> _stop{true};
    std::vector<uint8_t> _body;
    std::string _contentType = "audio/wav";
    std::vector<std::pair<std::string, std::string>> _extraHeaders;
    std::chrono::milliseconds _chunkDelay{0};
    size_t _chunkSize = 0;
    size_t _truncateAt = 0;
    bool _omitLength = false;
    size_t _pauseAfter = 0;
    std::mutex _bodyMutex;
    std::condition_variable _bodyCv;
    bool _bodyReleased = false;
    std::thread _thread;
    std::mutex _workersMutex;
    std::vector<std::thread> _workers;
};

// Waits for a condition, polling, with a timeout. Returns false on timeout.
template <typename Predicate>
bool WaitFor(Predicate predicate, int timeoutMs = 3000, int stepMs = 5)
{
    for (int elapsed = 0; elapsed < timeoutMs; elapsed += stepMs)
    {
        if (predicate())
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(stepMs));
    }
    return predicate();
}

}  // namespace fixtures
