// HTTP(S) streaming: BASS_StreamCreateURL, DOWNLOADPROC, file positions and the
// progressive-download lifecycle a streaming client relies on.
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "bass_test.hpp"

namespace
{
struct DownloadRecord
{
    std::mutex mutex;
    std::vector<uint8_t> body;
    std::string status;
    std::vector<std::string> headers;
    int statusCalls = 0;
    int endCalls = 0;
    bool bodyArrivedAfterStatus = true;

    static void CALLBACK Proc(const void* buffer, DWORD length, void* user)
    {
        auto* record = static_cast<DownloadRecord*>(user);
        std::lock_guard lock(record->mutex);
        if (buffer == nullptr)
        {
            ++record->endCalls;
            return;
        }
        if (length == 0)
        {
            // BASS hands over a double-NUL terminated status + header block.
            const auto* text = static_cast<const char*>(buffer);
            record->status = text;
            record->statusCalls++;
            for (const char* line = text + record->status.size() + 1; *line != '\0'; line += std::strlen(line) + 1)
            {
                record->headers.emplace_back(line);
            }
            return;
        }
        if (record->statusCalls == 0)
        {
            record->bodyArrivedAfterStatus = false;
        }
        const auto* bytes = static_cast<const uint8_t*>(buffer);
        record->body.insert(record->body.end(), bytes, bytes + length);
    }

    std::string Header(const std::string& name) const
    {
        for (const auto& line : headers)
        {
            const auto colon = line.find(':');
            if (colon == std::string::npos)
            {
                continue;
            }
            std::string key = line.substr(0, colon);
            for (auto& c : key)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            if (key != name)
            {
                continue;
            }
            std::string value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            {
                value.erase(value.begin());
            }
            return value;
        }
        return {};
    }
};

}  // namespace

TEST_CASE("network stream downloads progressively with BASS file positions", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 0.5);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(4096);
    server.SetChunkDelay(std::chrono::milliseconds(8));
    REQUIRE(server.Start());

    DownloadRecord record;
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, &DownloadRecord::Proc, &record);
    REQUIRE(stream != 0);

    BASS_CHANNELINFO info{};
    REQUIRE(BASS_ChannelGetInfo(stream, &info) == TRUE);
    REQUIRE(info.freq == 44100);
    REQUIRE(info.chans == 1);

    // The length is resolvable even though the body is still being downloaded.
    const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length != static_cast<QWORD>(-1));
    REQUIRE(BASS_ChannelBytes2Seconds(stream, length) == Approx(0.5).margin(0.02));

    // BASS_FILEPOS_END is the size of the *file*, as served by the server.
    REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END) == body.size());

    const QWORD downloaded = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD);
    REQUIRE(downloaded != static_cast<QWORD>(-1));

    // Wait for the transfer to finish; then everything arrived and the
    // connection is closed.
    REQUIRE(fixtures::WaitFor([stream] {
        return BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 0;
    }, 8000));
    REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD) == body.size());

    {
        std::lock_guard lock(record.mutex);
        REQUIRE(record.body.size() == body.size());
        REQUIRE(record.body == body);
        REQUIRE(record.endCalls == 1);
        REQUIRE(record.statusCalls == 0);  // BASS_STREAM_STATUS was not requested
    }

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("BASS_STREAM_STATUS delivers a BASS header block", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 0.3);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetHeader("X-Baol-Test", "yes");
    server.SetChunkSize(2048);
    server.SetChunkDelay(std::chrono::milliseconds(4));
    REQUIRE(server.Start());

    DownloadRecord record;
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, BASS_STREAM_STATUS,
                                                &DownloadRecord::Proc, &record);
    REQUIRE(stream != 0);

    // The status block must be delivered before the first body block: a client
    // may detach the callback immediately after BASS_StreamCreateURL returns.
    REQUIRE(fixtures::WaitFor([&record] {
        std::lock_guard lock(record.mutex);
        return record.statusCalls > 0;
    }));
    {
        std::lock_guard lock(record.mutex);
        REQUIRE(record.bodyArrivedAfterStatus);
    }

    {
        std::lock_guard lock(record.mutex);
        REQUIRE(record.status.rfind("HTTP/1.1 200", 0) == 0);
        REQUIRE(record.Header("content-type") == "audio/wav");
        REQUIRE(record.Header("x-baol-test") == "yes");
        REQUIRE(record.Header("content-length") == std::to_string(body.size()));
    }

    REQUIRE(fixtures::WaitFor([stream] {
        return BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 0;
    }, 8000));

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("network stream plays while downloading", "[net][playback]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 1.0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(2048);
    server.SetChunkDelay(std::chrono::milliseconds(6));
    REQUIRE(server.Start());

    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream != 0);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(fixtures::WaitFor(
        [stream] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }, 5000));

    const bool wasConnected = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1;
    INFO("connected while playing: " << wasConnected);

    // Seeking inside the already downloaded part works.
    REQUIRE(BASS_ChannelSetPosition(stream, 44100u * 2u / 2u, BASS_POS_BYTE | BASS_POS_FLUSH) == TRUE);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("BASS_ATTRIB_DOWNLOADPROC can be removed and replaced", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 1.0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(1024);
    server.SetChunkDelay(std::chrono::milliseconds(10));
    REQUIRE(server.Start());

    DownloadRecord record;
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, &DownloadRecord::Proc, &record);
    REQUIRE(stream != 0);
    REQUIRE(fixtures::WaitFor([&record] {
        std::lock_guard lock(record.mutex);
        return !record.body.empty();
    }));

    // Detaching the callback after connecting: no more data blocks must be
    // delivered (the end-of-download notification still is).
    DOWNLOADPROC* none = nullptr;
    REQUIRE(BASS_ChannelSetAttributeEx(stream, BASS_ATTRIB_DOWNLOADPROC, &none, sizeof(none)) == TRUE);
    size_t sizeAtDetach = 0;
    {
        std::lock_guard lock(record.mutex);
        sizeAtDetach = record.body.size();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    {
        std::lock_guard lock(record.mutex);
        REQUIRE(record.body.size() == sizeAtDetach);
    }

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("freeing a stream mid-download cancels promptly", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 4.0);  // large enough to still download
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(4096);
    server.SetChunkDelay(std::chrono::milliseconds(20));
    REQUIRE(server.Start());

    for (int round = 0; round < 3; ++round)
    {
        const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
        REQUIRE(stream != 0);
        REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1);

        const auto start = std::chrono::steady_clock::now();
        REQUIRE(BASS_StreamFree(stream) == TRUE);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        INFO("free took " << elapsed.count() << " ms");
        REQUIRE(elapsed < std::chrono::milliseconds(2000));
    }

    server.Stop();
}

TEST_CASE("download to file mirrors the client cache policy", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 0.4);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(2048);
    server.SetChunkDelay(std::chrono::milliseconds(5));
    REQUIRE(server.Start());

    const std::string path = std::filesystem::temp_directory_path().string() + "/baol_download.wav";

    struct FileSink
    {
        std::FILE* file = nullptr;
        std::atomic<bool> completed{false};

        static void CALLBACK Proc(const void* buffer, DWORD length, void* user)
        {
            auto* sink = static_cast<FileSink*>(user);
            if (buffer == nullptr)
            {
                sink->completed = true;
                return;
            }
            if (length != 0 && sink->file != nullptr)
            {
                std::fwrite(buffer, 1, length, sink->file);
            }
        }
    } sink;

    sink.file = std::fopen(path.c_str(), "wb");
    REQUIRE(sink.file != nullptr);

    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, &FileSink::Proc, &sink);
    REQUIRE(stream != 0);

    // AudioStreamDownloadToFile requires a resolvable length, otherwise the
    // partial file is discarded.
    const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length != static_cast<QWORD>(-1));
    REQUIRE(BASS_ChannelBytes2Seconds(stream, length) == Approx(0.4).margin(0.02));

    REQUIRE(fixtures::WaitFor([&sink] { return sink.completed.load(); }, 8000));
    std::fclose(sink.file);
    sink.file = nullptr;

    // A completed transfer: BASS_FILEPOS_DOWNLOAD has reached BASS_FILEPOS_END.
    const QWORD downloaded = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD);
    const QWORD end = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END);
    REQUIRE(downloaded == end);
    REQUIRE(downloaded == body.size());

    REQUIRE(BASS_StreamFree(stream) == TRUE);

    std::vector<uint8_t> written(body.size());
    std::FILE* file = std::fopen(path.c_str(), "rb");
    REQUIRE(file != nullptr);
    const size_t read = std::fread(written.data(), 1, written.size(), file);
    std::fclose(file);
    REQUIRE(read == body.size());
    REQUIRE(written == body);

    bass_test::RemoveFile(path);
    server.Stop();
}

TEST_CASE("a truncated transfer is reported as incomplete", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 1.0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetTruncateAt(body.size() / 2);  // header keeps the full length
    REQUIRE(server.Start());

    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream != 0);

    // The usual client policy: connected == 0 and downloaded < end means
    // "failed".
    REQUIRE(fixtures::WaitFor([stream] {
        return BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 0;
    }, 8000));

    const QWORD downloaded = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD);
    const QWORD end = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END);
    REQUIRE(downloaded != static_cast<QWORD>(-1));
    // A failed transfer is never "complete": either the end position is unknown
    // (-1) or more was promised than delivered. This is the exact condition
    // the condition a caching client checks.
    REQUIRE((end == static_cast<QWORD>(-1) || downloaded < end));
    const bool looksComplete = (end != static_cast<QWORD>(-1)) && (downloaded >= end);
    REQUIRE_FALSE(looksComplete);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("network stream errors are reported instead of hanging", "[net]")
{
    bass_test::Device device(0);

    SECTION("closed port")
    {
        // Nothing listens on port 1.
        const HSTREAM stream = BASS_StreamCreateURL("http://127.0.0.1:1/none.wav", 0, 0, nullptr, nullptr);
        REQUIRE(stream == 0);
        const int error = BASS_ErrorGetCode();
        REQUIRE((error == BASS_ERROR_NONET || error == BASS_ERROR_TIMEOUT));
    }

    SECTION("not an audio file")
    {
        fixtures::HttpServer server;
        const std::string garbage = "this is definitely not an audio file";
        server.SetBody(std::vector<uint8_t>(garbage.begin(), garbage.end()));
        server.SetContentType("text/plain");
        REQUIRE(server.Start());

        const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
        REQUIRE(stream == 0);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_FILEFORM);
        server.Stop();
    }

    SECTION("empty url")
    {
        REQUIRE(BASS_StreamCreateURL("", 0, 0, nullptr, nullptr) == 0);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }
}
