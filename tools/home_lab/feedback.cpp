#include "feedback.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <windows.h>
#include <mmsystem.h>

namespace lab {
namespace {

constexpr std::uint32_t rate = 24000;
constexpr std::uint32_t frames = rate * 110 / 1000;

// Little-endian mono PCM WAVE, including the header expected by SND_MEMORY.
struct Bubble {
    char riff[4] = {'R', 'I', 'F', 'F'};
    std::uint32_t riff_size = 36 + frames * 2;
    char wave_fmt[8] = {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
    std::uint32_t fmt_size = 16;
    std::uint16_t format = WAVE_FORMAT_PCM;
    std::uint16_t channels = 1;
    std::uint32_t sample_rate = rate;
    std::uint32_t bytes_per_second = rate * 2;
    std::uint16_t block_align = 2;
    std::uint16_t bits_per_sample = 16;
    char data[4] = {'d', 'a', 't', 'a'};
    std::uint32_t data_size = frames * 2;
    std::int16_t samples[frames];

    Bubble() {
        // A single rising resonance with a soft attack and a short, damped tail.
        double phase = 0;
        for (std::uint32_t i = 0; i < frames; ++i) {
            const double t = double(i) / rate;
            const double frequency = 1120.0 - 670.0 * std::exp(-t / .030);
            const double fade = 1.0 - double(i) / (frames - 1);
            const double envelope = (1.0 - std::exp(-t / .003)) * std::exp(-t / .020) * fade;
            samples[i] = static_cast<std::int16_t>(5600.0 * envelope * std::sin(phase));
            phase += 2.0 * std::numbers::pi * frequency / rate;
        }
    }
};
static_assert(offsetof(Bubble, samples) == 44);

} // namespace

bool play_feedback(bool enabled) {
    if (!enabled) return false;
    static const Bubble bubble; // PlaySoundW borrows the buffer during async playback.
    return PlaySoundW(reinterpret_cast<LPCWSTR>(&bubble), nullptr,
        SND_MEMORY | SND_ASYNC | SND_NODEFAULT | SND_NOSTOP) != FALSE;
}

} // namespace lab
