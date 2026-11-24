// BAOL (BASS Audio Open Library) - byte sources: files, memory, BASS_FILEPROCS and HTTP(S) streams.
#include <algorithm>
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
                                                 : (!ready ? BASS_ERROR_TIMEOUT : BASS_ERROR_NONET);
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
            if (_aborted || _finished)
            {
                return 0;
            }

            const auto timeout =
                std::chrono::milliseconds(_readTimeoutMs == 0 ? 1000 : static_cast<int>(_readTimeoutMs));
            _cv.wait_for(lock, timeout, [this] {
                return ReadInterrupted() || _aborted || _finished || _cursor < static_cast<int64_t>(_data.size());
            });

            if (_cursor >= static_cast<int64_t>(_data.size()) && !ReadInterrupted() && !_aborted && !_finished &&
                _readTimeoutMs != 0)
            {
                // BASS_CONFIG_NET_READTIMEOUT expired: treat the transfer as dead.
                _aborted = true;
                _error = BASS_ERROR_TIMEOUT;
                _cancel->store(true);
                _cv.notify_all();
                return 0;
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
        if (offset > static_cast<int64_t>(_data.size()) && !_finished)
        {
            const auto timeout = std::chrono::milliseconds(_readTimeoutMs == 0 ? 30000 : _readTimeoutMs);
            _cv.wait_for(lock, timeout, [this, offset] {
                return ReadInterrupted() || _aborted || _finished || offset <= static_cast<int64_t>(_data.size());
            });
        }
        if (ReadInterrupted() || offset > static_cast<int64_t>(_data.size()))
        {
            return false;
        }
        _cursor = offset;
        return true;
    }

    int64_t Tell() const override
    {
        std::lock_guard lock(_mutex);
        return _cursor;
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
            return static_cast<int64_t>(_data.size());
        }
        return -1;
    }

    int64_t Downloaded() const override
    {
        std::lock_guard lock(_mutex);
        return static_cast<int64_t>(_data.size());
    }

    bool Connected() const override
    {
        std::lock_guard lock(_mutex);
        return !_finished && !_aborted;
    }

    std::unique_ptr<IoSource> CompletedView(const std::atomic<bool>& closing) override
    {
        std::lock_guard lock(_mutex);
        if (!_completed)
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
            ~Restore() { callbackSource = previous; }
        } guard{callbackSource};
        callbackSource = this;
        proc(data, bytes, user);
    }
public:
    inline static thread_local const IoSource* callbackSource = nullptr;
private:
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

    void AppendBody(const std::string_view& data)
    {
        DOWNLOADPROC* proc = nullptr;
        void* user = nullptr;
        {
            std::lock_guard lock(_mutex);
            if (_aborted)
            {
                return;
            }
            _data.insert(_data.end(), data.begin(), data.end());
            _bodySeen = true;
            proc = _proc;
            user = _user;
        }
        _cv.notify_all();
        if (proc != nullptr)
        {
            InvokeDownload(proc, data.data(), static_cast<DWORD>(data.size()), user);
        }
    }

    bool OnHeader(const std::string_view& line)
    {
        bool statusReady = false;
        {
            std::lock_guard lock(_mutex);
            statusReady = ParseHeaderLine(line);
        }
        if (statusReady)
        {
            // Delivered before the first body block reaches the client: a caller
            // may detach the callback right after BASS_StreamCreateURL returns.
            FireStatus();
        }
        return !_cancel->load();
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
            _total = -1;
            _httpStatus = 0;
            _bodySeen = false;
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
            if (name == "content-length")
            {
                _total = std::atoll(value.c_str());
            }
        }
        return false;
    }

    void DownloadThread()
    {
        currentWorker = this;
        const std::string agent = Config().GetString(BASS_CONFIG_NET_AGENT).value_or("baol/0.1");
        cpr::Session session;
        session.SetUrl(cpr::Url{_url});
        session.SetRedirect(cpr::Redirect{true});
        session.SetUserAgent(cpr::UserAgent{agent});
        session.SetConnectTimeout(
            cpr::ConnectTimeout{static_cast<int>(_connectTimeoutMs == 0 ? 30000 : _connectTimeoutMs)});
        // Abort the transfer when it stalls for BASS_CONFIG_NET_READTIMEOUT.
        session.SetLowSpeed(
            cpr::LowSpeed{1, static_cast<int>((_readTimeoutMs == 0 ? 10000 : _readTimeoutMs) / 1000 + 1)});
        session.SetCancellationParam(_cancel);
        session.SetHeaderCallback(
            cpr::HeaderCallback{[this](const std::string_view& line, intptr_t) { return OnHeader(line); }});
        std::shared_ptr<std::atomic_bool> cancel = _cancel;
        session.SetWriteCallback(cpr::WriteCallback{[this, cancel](const std::string_view& data, intptr_t) {
            AppendBody(data);
            // `this` may already be gone if the user freed the stream inside the
            // callback; only the local copy is touched from here.
            return !cancel->load();
        }});
        cpr::Response response = session.Get();

        {
            std::lock_guard lock(_mutex);
            const bool httpOk = _httpStatus == 0 || (_httpStatus >= 200 && _httpStatus < 300);
            const bool transportOk = response.error.code == cpr::ErrorCode::OK;
            _completed = transportOk && httpOk && !_aborted;
            if (!_completed)
            {
                _error = transportOk ? BASS_ERROR_NONET : BASS_ERROR_TIMEOUT;
            }
            _finished = true;
        }
        _cv.notify_all();
        FireStatus();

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

    const std::string _url;
    const DWORD _flags;
    DOWNLOADPROC* _proc = nullptr;
    void* _user = nullptr;
    const DWORD _connectTimeoutMs;
    const DWORD _readTimeoutMs;
    const std::shared_ptr<std::atomic_bool> _cancel;

    mutable std::mutex _mutex;
    std::condition_variable _cv;
    std::vector<uint8_t> _data;
    const std::atomic<uint64_t>* _readGeneration = nullptr; // under _mutex
    uint64_t _expectedGeneration = 0;
    int64_t _cursor = 0;
    int64_t _total = -1;
    bool _finished = false;
    bool _aborted = false;
    bool _completed = false;
    bool _bodySeen = false;
    bool _statusDelivered = false;
    bool _headersDelivered = false;
    bool _terminalDelivered = false;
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
