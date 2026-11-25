#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace cronq {
namespace live_stt {

using TranscriptCallback = std::function<void(const std::string& text, bool isFinal, bool speechFinal)>;
using ErrorCallback = std::function<void(const std::string& error)>;

bool Start(const std::string& apiKey, TranscriptCallback onTranscript, ErrorCallback onError);
void SendAudio(const int16_t* pcm16, size_t samples);
void Stop();
bool IsConnected();

}  // namespace live_stt
}  // namespace cronq
