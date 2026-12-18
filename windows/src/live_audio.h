#pragma once
#include <cstdint>
#include <functional>
#include <vector>

namespace cronq {
namespace live_audio {

using AudioChunkCallback = std::function<void(const int16_t* pcm16, size_t samples)>;

bool Start(AudioChunkCallback cb);
void Stop();
bool IsRunning();

}  // namespace live_audio
}  // namespace cronq
