// BAOL (BASS Audio Open Library) - byte sources: files, memory, BASS_FILEPROCS and HTTP(S) streams.
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>

#include "cpr/cpr.h"

#include "internal.hpp"

namespace baol::impl
{

namespace
{
bool SeekFile(std::FILE* file, int64_t offset)
{
#if defined(_WIN32)
    return _fseeki64(file, offset, SEEK_SET) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

int64_t TellFile(std::FILE* file)
{
#if defined(_WIN32)
    return _ftelli64(file);
#else
    return static_cast<int64_t>(ftello(file));
#endif
}

// ---------------------------------------------------------------------------
// File / memory source
// ---------------------------------------------------------------------------
class FileSource final : public IoSource
{
    std::FILE* _file = nullptr;
    int64_t _start = 0;
    int64_t _size = 0;
    std::atomic<int64_t> _cursor{0};

public:
    ~FileSource() override
    {
        if (_file != nullptr)
        {
            std::fclose(_file);
        }
    }

    bool Open(const char* path, uint64_t offset, uint64_t length)
    {
        _file = std::fopen(path, "rb");
        if (_file == nullptr)
        {
            return Fail(BASS_ERROR_FILEOPEN);
        }
        // Determine the real file size first, then position at the requested
        // offset: BASS_StreamCreateFile(offset, length) addresses the file.
        if (!SeekFile(_file, 0))
        {
            return Fail(BASS_ERROR_FILEOPEN);
        }
#if defined(_WIN32)
        const int64_t fileSize = _fseeki64(_file, 0, SEEK_END) == 0 ? _ftelli64(_file) : -1;
#else
        const int64_t fileSize = fseeko(_file, 0, SEEK_END) == 0 ? static_cast<int64_t>(ftello(_file)) : -1;
#endif
        if (fileSize < 0)
        {
            return Fail(BASS_ERROR_FILEOPEN);
        }
        if (!SeekFile(_file, static_cast<int64_t>(offset)))
        {
            return Fail(BASS_ERROR_POSITION);
        }
        _start = static_cast<int64_t>(offset);
        _size = (length != 0) ? static_cast<int64_t>(length)
                              : (fileSize > _start ? fileSize - _start : 0);
        if (_size <= 0)
        {
            return Fail(BASS_ERROR_EMPTY);
        }
        _cursor = _start;
        return true;
    }

    size_t Read(void* dst, size_t bytes) override
    {
        const int64_t remaining = _size - (_cursor - _start);
        if (remaining <= 0)
        {
            return 0;
        }
        const size_t want = static_cast<size_t>(std::min<int64_t>(remaining, static_cast<int64_t>(bytes)));
        const size_t got = std::fread(dst, 1, want, _file);
        _cursor += static_cast<int64_t>(got);
        return got;
    }

    bool Seek(int64_t offset) override
    {
        if (offset < 0 || offset > _size)
        {
            return false;
        }
        if (!SeekFile(_file, _start + offset))
        {
            return false;
        }
        _cursor = _start + offset;
        return true;
    }

    int64_t Tell() const override { return _cursor - _start; }
    int64_t Length() const override { return _size; }
};

class MemorySource final : public IoSource
{
    const uint8_t* _base = nullptr;
    int64_t _size = 0;
    int64_t _cursor = 0;
    const std::atomic<bool>* _cancel = nullptr;

public:
    explicit MemorySource(const std::atomic<bool>* cancel = nullptr) : _cancel(cancel) {}

    bool Open(const void* data, uint64_t offset, uint64_t length)
    {
        if (data == nullptr)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        _base = static_cast<const uint8_t*>(data) + offset;
        _size = static_cast<int64_t>(length);
        if (_size <= 0)
        {
            return Fail(BASS_ERROR_EMPTY);
        }
        _cursor = 0;
        return true;
    }

    size_t Read(void* dst, size_t bytes) override
    {
        const int64_t remaining = _size - _cursor;
        if (remaining <= 0 || (_cancel && _cancel->load()))
        {
            return 0;
        }
        const size_t want = static_cast<size_t>(std::min<int64_t>(remaining, static_cast<int64_t>(bytes)));
        std::memcpy(dst, _base + _cursor, want);
        _cursor += static_cast<int64_t>(want);
        return want;
    }

    bool Seek(int64_t offset) override
    {
        if (offset < 0 || offset > _size || (_cancel && _cancel->load()))
        {
            return false;
        }
        _cursor = offset;
        return true;
    }

    int64_t Tell() const override { return _cursor; }
    int64_t Length() const override { return _size; }
};

// ---------------------------------------------------------------------------
// BASS_FILEPROCS source (BASS_StreamCreateFileUser, STREAMFILE_NOBUFFER)
// ---------------------------------------------------------------------------
class UserProcSource final : public IoSource
{
    const BASS_FILEPROCS* _procs = nullptr;
    void* _user = nullptr;
    int64_t _cursor = 0;
    int64_t _length = -1;
    bool _closeArmed = false;

public:
    ~UserProcSource() override
    {
        // BASS does not call the close proc when stream creation fails: clients
        // (e.g. the ambient sound system) free their state themselves in that
        // case, so closing here would double free it.
        if (_closeArmed && _procs != nullptr && _procs->close != nullptr)
        {
            _procs->close(_user);
        }
    }

    void ArmClose() override { _closeArmed = true; }

    bool Open(const BASS_FILEPROCS* procs, void* user)
    {
        if (procs == nullptr || procs->read == nullptr || procs->seek == nullptr)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        _procs = procs;
        _user = user;
        if (procs->length != nullptr)
        {
            _length = static_cast<int64_t>(procs->length(user));
        }
        if (procs->seek != nullptr && !_procs->seek(0, _user))
        {
            return Fail(BASS_ERROR_FILEOPEN);
        }
        _cursor = 0;
        return true;
    }

    size_t Read(void* dst, size_t bytes) override
    {
        const DWORD got = _procs->read(dst, static_cast<DWORD>(std::min<size_t>(bytes, 1u << 30)), _user);
        _cursor += static_cast<int64_t>(got);
        return got;
    }

    bool Seek(int64_t offset) override
    {
        if (offset < 0 || (_length >= 0 && offset > _length))
        {
            return false;
        }
        if (_procs->seek != nullptr && !_procs->seek(static_cast<QWORD>(offset), _user))
        {
            return false;
        }
        _cursor = offset;
        return true;
    }

    int64_t Tell() const override { return _cursor; }
    int64_t Length() const override { return _length; }
};

// ---------------------------------------------------------------------------
// HTTP(S) source
// ---------------------------------------------------------------------------
class UrlSource final : public IoSource, public std::enable_shared_from_this<UrlSource>
{
public:
    UrlSource(std::string url, DWORD flags, DOWNLOADPROC* proc, void* user, DWORD connectTimeoutMs, DWORD readTimeoutMs)
        : _url(std::move(url)),
          _flags(flags),
          _proc(proc),
          _user(user),
          _connectTimeoutMs(connectTimeoutMs),
          _readTimeoutMs(readTimeoutMs),
          _allowUntrusted(Config().Get(BASS_CONFIG_BAOL_TLS_ALLOW_UNTRUSTED) != 0),
          _cancel(std::make_shared<std::atomic_bool>(false))
    {}

    ~UrlSource() override
    {
        Abort();
        if (_thread.joinable())
        {
            // A client callback can destroy the stream from the download thread.
            if (_thread.get_id() == std::this_thread::get_id())
            {
                _thread.detach();
            }
            else
            {
                _thread.join();
            }
        }
    }

    bool Start()
    {
        // The download thread keeps the source alive: a client may free the
        // stream from inside a DOWNLOADPROC callback.
        std::shared_ptr<UrlSource> self = shared_from_this();
        _thread = std::thread([self] { self->DownloadThread(); });

        std::unique_lock lock(_mutex);
        const auto timeout = std::chrono::milliseconds(_connectTimeoutMs == 0 ? 30000 : _connectTimeoutMs);
        const bool ready = _cv.wait_for(lock, timeout,
                                        [this] { return !_data.empty() || _finished || _aborted; });
        if (!ready || (_data.empty() && _finished))
        {
            const int error = _error != BASS_OK ? _error
                                                 : (!ready ? BASS_ERROR_TIMEOUT : BASS_ERROR_FILEOPEN);
            lock.unlock();
            Abort();
            return Fail(error);
        }
        return true;
    }

    // ---- IoSource
    size_t Read(void* dst, size_t bytes) override
    {
        std::unique_lock lock(_mutex);
        for (;;)
        {
            if (ReadInterrupted())
            {
                return 0;
            }
            const int64_t available = static_cast<int64_t>(_data.size());
            if (_cursor < available)
            {
                const size_t want =
                    static_cast<size_t>(std::min<int64_t>(available - _cursor, static_cast<int64_t>(bytes)));
                std::memcpy(dst, _data.data() + _cursor, want);
                _cursor += static_cast<int64_t>(want);
                return want;
            }
            if (_aborted || _finished || OnWorker())
            {
                return 0;
            }

            const auto ready = [this] {
                return ReadInterrupted() || _aborted || _finished || _cursor < static_cast<int64_t>(_data.size());
            };
            // The transport owns the network deadline and may resume a broken
            // transfer. While a user callback runs, however, the worker cannot
            // make progress and may need a lock held by the reader.
            if (_workerInCallback)
            {
                const auto timeout = std::chrono::milliseconds(_readTimeoutMs == 0 ? 30000 : _readTimeoutMs);
                if (!_cv.wait_for(lock, timeout, [&] { return ready() || !_workerInCallback; }))
                    return 0;
            }
            else
            {
                _cv.wait(lock, [&] { return ready() || _workerInCallback; });
            }
        }
    }

    bool Seek(int64_t offset) override
    {
        if (offset < 0)
        {
            return false;
        }
        std::unique_lock lock(_mutex);
        if (offset > Received() && !_finished && !OnWorker())
        {
            const auto timeout = std::chrono::milliseconds(_readTimeoutMs == 0 ? 30000 : _readTimeoutMs);
            _cv.wait_for(lock, timeout, [this, offset] {
                return ReadInterrupted() || _aborted || _finished || offset <= Received();
            });
        }
        if (ReadInterrupted() || offset < _dropped || offset > Received())
        {
            return false;
        }
        _cursor = offset - _dropped;
        return true;
    }

    int64_t Tell() const override
    {
        std::lock_guard lock(_mutex);
        return _dropped + _cursor;
    }

    int64_t Length() const override
    {
        std::lock_guard lock(_mutex);
        if (_finished && !_completed)
        {
            // Clients treat DOWNLOAD == END as success; a failed transfer must
            // not look complete, whatever the headers claimed.
            return -1;
        }
        if (_total >= 0)
        {
            return _total;
        }
        // Without Content-Length the size is only known once the transfer ended
        // successfully; a truncated transfer must not look complete.
        if (_completed)
        {
            return Received();
        }
        return -1;
    }

    int64_t Downloaded() const override
    {
        std::lock_guard lock(_mutex);
        return Received();
    }

    bool Connected() const override
    {
        std::lock_guard lock(_mutex);
        return !_finished && !_aborted;
    }

    std::unique_ptr<IoSource> CompletedView(const std::atomic<bool>& closing) override
    {
        std::lock_guard lock(_mutex);
        if (!_completed || _dropped > 0)
        {
            return {};
        }
        // _data is immutable after completion. The metadata worker keeps
        // this UrlSource alive and uses a separate cursor.
        auto view = std::make_unique<MemorySource>(&closing);
        if (!view->Open(_data.data(), 0, _data.size()))
            return {};
        return view;
    }

    void SetReadGeneration(const std::atomic<uint64_t>* generation, uint64_t expected) override
    {
        std::lock_guard lock(_mutex);
        _readGeneration = generation;
        _expectedGeneration = expected;
    }

    void WakeReader() override
    {
        std::lock_guard lock(_mutex);
        _cv.notify_all();
    }

    bool WaitForEnd(int timeoutMs) override
    {
        std::unique_lock lock(_mutex);
        return _cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                            [this] { return _finished || _aborted; });
    }

    void Abort() override
    {
        {
            std::lock_guard lock(_mutex);
            _aborted = true;
            _cancel->store(true);
        }
        _cv.notify_all();
    }

    inline static thread_local UrlSource* currentWorker = nullptr;
    bool OnWorker() const override { return currentWorker == this; }
    void Shutdown() override
    {
        Abort();
        if (_thread.joinable())
        {
            if (_thread.get_id() == std::this_thread::get_id())
            {
                _thread.detach();
            }
            else
            {
                _thread.join();
            }
        }
        // The terminal notification must have run before BASS_StreamFree returns,
        // even if the transfer never started or was cancelled.
        DOWNLOADPROC* proc = nullptr;
        void* user = nullptr;
        {
            std::lock_guard lock(_mutex);
            if (_terminalDelivered)
            {
                return;
            }
            _terminalDelivered = true;
            proc = _proc;
            user = _user;
        }
        if (proc != nullptr)
        {
            InvokeDownload(proc, nullptr, 0, user);
        }
    }

    void SetDownloadProc(DOWNLOADPROC* proc, void* user)
    {
        std::lock_guard lock(_mutex);
        _proc = proc;
        _user = user;
    }

    bool SetDownloadProcOnSource(DOWNLOADPROC* proc, void* user)
    {
        SetDownloadProc(proc, user);
        return true;
    }

private:
    void InvokeDownload(DOWNLOADPROC* proc, const void* data, DWORD bytes, void* user)
    {
        struct Restore {
            const IoSource* previous;
            UrlSource* worker;
            ~Restore()
            {
                callbackSource = previous;
                if (worker) worker->SetWorkerInCallback(false);
            }
        } guard{callbackSource, OnWorker() ? this : nullptr};
        callbackSource = this;
        if (guard.worker) SetWorkerInCallback(true);
        proc(data, bytes, user);
    }
public:
    inline static thread_local const IoSource* callbackSource = nullptr;
private:
    void SetWorkerInCallback(bool active)
    {
        std::lock_guard lock(_mutex);
        _workerInCallback = active;
        _cv.notify_all();
    }

    bool ReadInterrupted() const
    {
        return _readGeneration && _readGeneration->load() != _expectedGeneration;
    }

    void FireStatus()
    {
        DOWNLOADPROC* proc = nullptr;
        void* user = nullptr;
        std::string block;
        {
            std::lock_guard lock(_mutex);
            if (_statusDelivered || (_flags & BASS_STREAM_STATUS) == 0)
            {
                return;
            }
            _statusDelivered = true;
            proc = _proc;
            user = _user;
            block = _headers;
        }
        if (proc != nullptr && !block.empty())
        {
            InvokeDownload(proc, block.c_str(), 0, user);
        }
    }

    // Body bytes received so far, including the dropped ones. Caller holds the lock.
    int64_t Received() const { return _dropped + static_cast<int64_t>(_data.size()); }

    // Makes room for `bytes` more. Returns false when the transfer was aborted.
    bool ReserveBody(std::unique_lock<std::mutex>& lock, size_t bytes)
    {
        // Growing the vector copies everything downloaded so far while readers
        // wait for the lock. Reserve the announced length up front, but bounded:
        // the server controls it.
        _data.reserve(static_cast<size_t>(_total < 0 ? kUnsizedWindow : std::min(_total, kMaxReserve)));
        // A body without a length may be an endless radio stream.
        while (_total < 0 && static_cast<int64_t>(_data.size() + bytes) > kUnsizedWindow)
        {
            if (_aborted)
            {
                return false;
            }
            if (_cursor < kUnsizedWindow / 2)
            {
                // The client may only be saving a decoding channel through its
                // DOWNLOADPROC, never reading it: holding would never end.
                if (_proc != nullptr && (_flags & BASS_STREAM_DECODE) != 0)
                {
                    return true;
                }
                // Hold the transfer until enough is played. Polling is fine: at
                // least half of the window is still buffered for the reader.
                _cv.wait_for(lock, std::chrono::milliseconds(500));
                continue;
            }
            _data.erase(_data.begin(), _data.begin() + static_cast<std::ptrdiff_t>(_cursor));
            _dropped += _cursor;
            _cursor = 0;
        }
        return true;
    }

    bool AppendBody(const std::string_view& data)
    {
        DOWNLOADPROC* proc = nullptr;
        void* user = nullptr;
        {
            std::unique_lock lock(_mutex);
            // Do not hand HTTP error/redirect pages to the audio decoder or
            // the caller's cache writer, even if the body is playable audio.
            if (_aborted || !HttpStatusOk(_httpStatus) || (_resumeFrom > 0 && !_resumeAccepted))
            {
                return !_aborted;
            }
            if (_resumeFrom > 0 && data.size() > static_cast<uint64_t>(_total) - _data.size())
            {
                _error = BASS_ERROR_FILEOPEN;
                return false;
            }
            if (!ReserveBody(lock, data.size()))
            {
                return false;
            }
            _data.insert(_data.end(), data.begin(), data.end());
            proc = _proc;
            user = _user;
        }
        _cv.notify_all();
        if (proc != nullptr)
        {
            InvokeDownload(proc, data.data(), static_cast<DWORD>(data.size()), user);
        }
        return true;
    }

    bool OnHeader(const std::string_view& line)
    {
        bool statusReady = false;
        bool rejected = false;
        {
            std::lock_guard lock(_mutex);
            statusReady = ParseHeaderLine(line);
            if (statusReady && _resumeFrom > 0 && _httpStatus == 206)
            {
                _resumeAccepted = !_encoded && _responseRange == "bytes " + std::to_string(_resumeFrom) + "-" +
                    std::to_string(_total - 1) + "/" + std::to_string(_total) &&
                    (_responseLength == -1 || _responseLength == _total - _resumeFrom) &&
                    (_validator.empty() || (_validatorIsETag ? _responseETag : _responseModified) == _validator);
                rejected = !_resumeAccepted;
            }
            else if (statusReady && _resumeFrom > 0 && _httpStatus >= 200 && _httpStatus < 300)
            {
                // A server that ignored the range (or changed the entity)
                // may send a full 200 response. Never append it to the prefix.
                rejected = true;
            }
            if (statusReady && (_httpStatus >= 400 || rejected))
            {
                // The request has already failed. Do not wait for an error
                // body that may never arrive. Let curl follow redirects.
                _error = BASS_ERROR_FILEOPEN;
                rejected = true;
            }
        }
        if (statusReady && _resumeFrom == 0)
        {
            // Delivered before the first body block reaches the client: a caller
            // may detach the callback right after BASS_StreamCreateURL returns.
            FireStatus();
        }
        return !rejected && !_cancel->load();
    }

    // Returns true when the header block just ended. Caller holds the lock.
    bool ParseHeaderLine(const std::string_view& line)
    {
        if (_aborted)
        {
            return false;
        }

        std::string text(line);
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n'))
        {
            text.pop_back();
        }

        if (text.rfind("HTTP/", 0) == 0)
        {
            // New response block (redirect or the final response): drop the
            // metadata of the previous one, including its Content-Length.
            _headers.clear();
            _headers.append(text);
            _headers.push_back('\0');
            if (_resumeFrom == 0) _total = -1;
            _responseLength = -1;
            _responseRange.clear();
            _responseETag.clear();
            _responseModified.clear();
            _acceptRanges = false;
            _encoded = false;
            _resumeAccepted = false;
            _httpStatus = 0;
            // Each response has its own header block: the final one must be
            // delivered even after a redirect.
            if (_headersDelivered)
            {
                _statusDelivered = false;
            }
            _headersDelivered = true;
            const auto space = text.find(' ');
            if (space != std::string::npos)
            {
                _httpStatus = std::atoi(text.c_str() + space + 1);
            }
            return false;
        }

        if (text.empty())
        {
            // End of the header block.
            _headers.push_back('\0');
            return true;
        }

        _headers.append(text);
        _headers.push_back('\0');

        const auto colon = text.find(':');
        if (colon != std::string::npos)
        {
            std::string name = text.substr(0, colon);
            for (char& c : name)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            std::string value = text.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            {
                value.erase(value.begin());
            }
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
            {
                value.pop_back();
            }
            if (name == "content-length")
            {
                int64_t length = 0;
                const auto end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, length);
                if (parsed.ec == std::errc{} && parsed.ptr == end && length >= 0)
                {
                    _responseLength = length;
                    if (_resumeFrom == 0) _total = length;
                }
            }
            else if (name == "accept-ranges") _acceptRanges = value == "bytes";
            else if (name == "content-range") _responseRange = std::move(value);
            else if (name == "etag") _responseETag = std::move(value);
            else if (name == "last-modified") _responseModified = std::move(value);
            else if (name == "content-encoding") _encoded = !value.empty() && value != "identity";
        }
        return false;
    }

    static bool HttpStatusOk(int status)
    {
        return status == 0 || (status >= 200 && status < 300);
    }

    static int DownloadError(cpr::ErrorCode code)
    {
        using cpr::ErrorCode;
        switch (code)
        {
            case ErrorCode::OPERATION_TIMEDOUT:
                return BASS_ERROR_TIMEOUT;
            case ErrorCode::UNSUPPORTED_PROTOCOL:
                return BASS_ERROR_PROTOCOL;
            case ErrorCode::SSL_CONNECT_ERROR:
            case ErrorCode::SSL_CERTPROBLEM:
            case ErrorCode::PEER_FAILED_VERIFICATION:
            case ErrorCode::SSL_CACERT_BADFILE:
            case ErrorCode::SSL_ISSUER_ERROR:
                return BASS_ERROR_SSL;
            case ErrorCode::OUT_OF_MEMORY:
                return BASS_ERROR_MEM;
            default:
                // BASS uses FILEOPEN for an unreachable or rejecting host.
                return BASS_ERROR_FILEOPEN;
        }
    }

    bool CanResume(cpr::ErrorCode code, bool readTimedOut) const
    {
        using cpr::ErrorCode;
        return !_aborted && _error == BASS_OK && _httpStatus == 200 && _acceptRanges && !_encoded &&
               !_data.empty() && _total > static_cast<int64_t>(_data.size()) &&
               (readTimedOut || code == ErrorCode::PARTIAL_FILE || code == ErrorCode::RECV_ERROR ||
                code == ErrorCode::OPERATION_TIMEDOUT);
    }

    cpr::Response DownloadAttempt(const std::string& agent, bool& readTimedOut, const cpr::Url& url)
    {
        using Clock = std::chrono::steady_clock;
        std::optional<Clock::time_point> lastBody;
        readTimedOut = false;
        // The first attempt is bounded by Start before any body arrives.
        // Bound waiting for the resumed response as well, including headers.
        if (_resumeFrom > 0) lastBody = Clock::now();
        const DWORD idleMs = _resumeFrom > 0 && _readTimeoutMs == 0
            ? (_connectTimeoutMs == 0 ? 30000 : _connectTimeoutMs) : _readTimeoutMs;
        cpr::Session session;
        session.SetUrl(url);
        if (_allowUntrusted)
        {
            session.SetSslOptions(cpr::Ssl(cpr::ssl::VerifyPeer{false}, cpr::ssl::VerifyHost{true}));
        }
        session.SetRedirect(cpr::Redirect{_resumeFrom == 0});
        session.SetUserAgent(cpr::UserAgent{agent});
        session.SetAcceptEncoding(cpr::AcceptEncoding{cpr::AcceptEncodingMethods::identity});
        if (_resumeFrom > 0)
        {
            cpr::Header headers{{"Range", "bytes=" + std::to_string(_resumeFrom) + "-"}};
            if (!_validator.empty()) headers["If-Range"] = _validator;
            session.SetHeader(headers);
        }
        session.SetConnectTimeout(
            cpr::ConnectTimeout{static_cast<int>(_connectTimeoutMs == 0 ? 30000 : _connectTimeoutMs)});
        // Curl's low-speed limit measures rate, not time since the last byte:
        // a large prefix can mask a stalled transfer long after the deadline.
        // Bound idle time on the worker even when nobody is decoding the stream.
        session.SetCancellationParam(_cancel);
        session.SetProgressCallback(cpr::ProgressCallback{
            [idleMs, &lastBody, &readTimedOut](auto, auto, auto, auto, intptr_t) {
                readTimedOut = idleMs != 0 && lastBody &&
                               Clock::now() - *lastBody >= std::chrono::milliseconds(idleMs);
                return !readTimedOut;
            }});
        session.SetHeaderCallback(
            cpr::HeaderCallback{[this](const std::string_view& line, intptr_t) { return OnHeader(line); }});
        std::shared_ptr<std::atomic_bool> cancel = _cancel;
        session.SetWriteCallback(cpr::WriteCallback{[this, cancel, &lastBody](const std::string_view& data, intptr_t) {
            if (!AppendBody(data)) return false;
            // Time spent in DOWNLOADPROC is not network idle time.
            if (!data.empty()) lastBody = Clock::now();
            // The callback can free the stream; use the local cancellation copy.
            return !cancel->load();
        }});
        return session.Get();
    }

    void DownloadThread()
    {
        currentWorker = this;
        const std::string agent = Config().GetString(BASS_CONFIG_NET_AGENT).value_or("baol/0.1");
        bool readTimedOut = false;
        const auto first = DownloadAttempt(agent, readTimedOut, cpr::Url{_url});
        auto transportError = first.error.code;
        {
            std::lock_guard lock(_mutex);
            if (!first.url.str().empty() && CanResume(transportError, readTimedOut))
            {
                _resumeFrom = static_cast<int64_t>(_data.size());
                _validatorIsETag = !_responseETag.empty() && _responseETag.front() == '"';
                _validator = _validatorIsETag ? _responseETag : _responseModified;
            }
        }
        // Retry exactly the resolved resource, without following new redirects:
        // even a matching ETag is not meaningful across different URLs.
        // Never replay the prefix or emit the terminal callback between attempts.
        if (_resumeFrom > 0 && !_cancel->load())
            transportError = DownloadAttempt(agent, readTimedOut, first.url).error.code;
        {
            std::lock_guard lock(_mutex);
            const bool httpOk = HttpStatusOk(_httpStatus);
            const bool resumed = _resumeFrom == 0 ||
                (_resumeAccepted && static_cast<int64_t>(_data.size()) == _total);
            _completed = transportError == cpr::ErrorCode::OK && httpOk && resumed && !_aborted && _error == BASS_OK;
            if (!_completed && _error == BASS_OK)
            {
                _error = readTimedOut ? BASS_ERROR_TIMEOUT : DownloadError(transportError);
            }
            _finished = true;
        }
        _cv.notify_all();
        if (_resumeFrom == 0) FireStatus();

        DOWNLOADPROC* proc = nullptr;
        void* user = nullptr;
        {
            std::lock_guard lock(_mutex);
            if (_terminalDelivered)
            {
                return;
            }
            _terminalDelivered = true;
            proc = _proc;
            user = _user;
        }
        if (proc != nullptr)
        {
            // NULL/0 marks the end of the transfer, exactly like BASS. It runs on
            // this thread so that clients which destroy their download state here
            // observe the callback before BASS_StreamFree returns; the thread
            // holds its own reference to this object, so a stream freed inside
            // the callback stays valid for the rest of DownloadThread.
            InvokeDownload(proc, nullptr, 0, user);
        }
    }

    // Most of a body without Content-Length that is kept in memory.
    static constexpr int64_t kUnsizedWindow = 16 << 20;
    static constexpr int64_t kMaxReserve = 32 << 20;

    const std::string _url;
    const DWORD _flags;
    DOWNLOADPROC* _proc = nullptr;
    void* _user = nullptr;
    const DWORD _connectTimeoutMs;
    const DWORD _readTimeoutMs;
    const bool _allowUntrusted;
    const std::shared_ptr<std::atomic_bool> _cancel;

    mutable std::mutex _mutex;
    std::condition_variable _cv;
    std::vector<uint8_t> _data;
    int64_t _dropped = 0;  // played bytes removed from the front of _data
    const std::atomic<uint64_t>* _readGeneration = nullptr; // under _mutex
    uint64_t _expectedGeneration = 0;
    int64_t _cursor = 0;   // index into _data
    int64_t _total = -1;
    int64_t _responseLength = -1;
    int64_t _resumeFrom = 0;
    bool _acceptRanges = false;
    bool _encoded = false;
    bool _resumeAccepted = false;
    bool _validatorIsETag = false;
    std::string _responseRange;
    std::string _responseETag;
    std::string _responseModified;
    std::string _validator;
    bool _finished = false;
    bool _aborted = false;
    bool _completed = false;
    bool _statusDelivered = false;
    bool _headersDelivered = false;
    bool _terminalDelivered = false;
    bool _workerInCallback = false;
    int _httpStatus = 0;
    int _error = BASS_OK;
    std::string _headers;
    std::thread _thread;
};

}  // namespace

std::unique_ptr<IoSource> OpenFileSource(const void* file, bool memory, uint64_t offset, uint64_t length)
{
    if (memory)
    {
        auto source = std::make_unique<MemorySource>();
        if (!source->Open(file, offset, length))
        {
            return nullptr;
        }
        return source;
    }
    if (file == nullptr)
    {
        Fail(BASS_ERROR_ILLPARAM);
        return nullptr;
    }
    auto source = std::make_unique<FileSource>();
    if (!source->Open(static_cast<const char*>(file), offset, length))
    {
        return nullptr;
    }
    return source;
}

std::unique_ptr<IoSource> OpenUserProcSource(const BASS_FILEPROCS* procs, void* user)
{
    auto source = std::make_unique<UserProcSource>();
    if (!source->Open(procs, user))
    {
        return nullptr;
    }
    return source;
}

std::shared_ptr<IoSource> OpenUrlSource(const std::string& url,
                                        DWORD flags,
                                        DOWNLOADPROC* proc,
                                        void* user,
                                        int* errorOut,
                                        DWORD connectTimeoutMs,
                                        DWORD readTimeoutMs)
{
    auto source = std::make_shared<UrlSource>(url, flags, proc, user, connectTimeoutMs, readTimeoutMs);
    if (!source->Start())
    {
        if (errorOut != nullptr)
        {
            *errorOut = ErrorSlot();
        }
        // No handle was returned, so the caller may immediately destroy its
        // DOWNLOADPROC state. Wait for any terminal/status callback first.
        source->Shutdown();
        return nullptr;
    }
    return source;
}

bool SetUrlDownloadProc(IoSource* source, DOWNLOADPROC* proc, void* user)
{
    if (source == nullptr)
    {
        return false;
    }
    auto* urlSource = dynamic_cast<UrlSource*>(source);
    if (urlSource == nullptr)
    {
        return false;
    }
    urlSource->SetDownloadProc(proc, user);
    return true;
}

bool IsUrlSource(const IoSource* source)
{
    return dynamic_cast<const UrlSource*>(source) != nullptr;
}

const IoSource* CurrentDownloadCallback() { return UrlSource::callbackSource; }

}  // namespace baol::impl
