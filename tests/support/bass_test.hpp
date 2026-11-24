// Shared test helpers: device guard, temporary files, signal analysis.
#pragma once

// M_PI is a POSIX extension, not standard C++: MinGW and MSVC do not define it
// unless _USE_MATH_DEFINES is set before <cmath>, so provide it once here.
#if !defined(M_PI)
#define M_PI 3.14159265358979323846
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "bass.h"
#include "bass_fx.h"

#include "fixtures.hpp"

// Catch2 v3 no longer injects Approx into the global namespace.
using Catch::Approx;

namespace bass_test
{

// Initialises BASS on the "No sound" device by default: that maps to
// OpenAL-Soft's null backend, which is deterministic and works on headless CI.
struct Device
{
    explicit Device(int index = 0, DWORD freq = 44100, DWORD flags = 0)
    {
        INFO("BASS_Init(" << index << ")");
        REQUIRE(BASS_Init(index, freq, flags, nullptr, nullptr) == TRUE);
    }

    ~Device() { BASS_Free(); }

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
};

inline void ResetError()
{
    BASS_ErrorGetCode();
}

inline std::string WriteTempFile(const std::string& name, const std::vector<uint8_t>& bytes)
{
    const auto path = std::filesystem::temp_directory_path() / ("baol_test_" + name);
    std::FILE* file = std::fopen(path.string().c_str(), "wb");
    REQUIRE(file != nullptr);
    if (!bytes.empty())
    {
        REQUIRE(std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size());
    }
    std::fclose(file);
    return path.string();
}

inline void RemoveFile(const std::string& path)
{
    std::error_code error;
    std::filesystem::remove(path, error);
}

inline std::string TestDataPath(const std::string& name)
{
    // BAOL_TEST_DATA_DIR lets a copied test binary find the fixtures on another
    // machine (cross-platform runs) without baking in a path from the build host.
    if (const char* dir = std::getenv("BAOL_TEST_DATA_DIR"))
    {
        return std::string(dir) + "/" + name;
    }
#ifdef BAOL_TEST_DATA_DIR
    return std::string(BAOL_TEST_DATA_DIR) + "/" + name;
#else
    return name;
#endif
}

inline double Rms(const int16_t* samples, size_t count)
{
    if (count == 0)
    {
        return 0.0;
    }
    double sum = 0.0;
    for (size_t i = 0; i < count; ++i)
    {
        const double value = static_cast<double>(samples[i]) / 32768.0;
        sum += value * value;
    }
    return std::sqrt(sum / static_cast<double>(count));
}

// Decodes the whole (or up to maxBytes) of a decode channel into 16-bit PCM.
inline std::vector<int16_t> DrainChannel(HSTREAM stream, size_t maxBytes = 1u << 20)
{
    std::vector<int16_t> out;
    std::vector<uint8_t> buffer(64 * 1024);
    while (out.size() * sizeof(int16_t) < maxBytes)
    {
        const DWORD got = BASS_ChannelGetData(stream, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (got == static_cast<DWORD>(-1) || got == 0)
        {
            break;
        }
        const size_t samples = got / sizeof(int16_t);
        const auto* values = reinterpret_cast<const int16_t*>(buffer.data());
        out.insert(out.end(), values, values + samples);
    }
    return out;
}

inline void WaitForState(HSTREAM stream, DWORD expected, int timeoutMs = 3000)
{
    REQUIRE(fixtures::WaitFor([stream, expected] { return BASS_ChannelIsActive(stream) == expected; },
                              timeoutMs));
}

}  // namespace bass_test
