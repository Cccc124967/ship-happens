#pragma once

namespace lab {

// True only when playback started. Disabled feedback never touches the audio device.
bool play_feedback(bool enabled);

} // namespace lab
