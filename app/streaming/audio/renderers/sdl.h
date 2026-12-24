#pragma once

#include "renderer.h"
#include "SDL_compat.h"

#include <vector>

class SdlAudioRenderer : public IAudioRenderer
{
public:
    SdlAudioRenderer();

    virtual ~SdlAudioRenderer();

    virtual bool prepareForPlayback(const OPUS_MULTISTREAM_CONFIGURATION* opusConfig);

    virtual void* getAudioBuffer(int* size);

    virtual bool submitAudio(int bytesWritten);

    virtual AudioFormat getAudioBufferFormat();

private:
    void updatePlaybackRate(double queuedMs);
    void resample(const float* samples, int frames);

    SDL_AudioDeviceID m_AudioDevice;
    void* m_AudioBuffer;
    Uint32 m_FrameSize;
    Uint32 m_FrameDurationMs;
    int m_ChannelCount;
    double m_BytesPerMs;

    // Lowest queue level seen in the current measurement window
    double m_MinQueuedMs;
    Uint32 m_WindowMs;

    // Input frames consumed per output frame
    double m_PlaybackRate;
    double m_ResamplePosition;
    std::vector<float> m_ResampleKernel;
    std::vector<float> m_ResampleInput;
    std::vector<float> m_ResampleOutput;
};
