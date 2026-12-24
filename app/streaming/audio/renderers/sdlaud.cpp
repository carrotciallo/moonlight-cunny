#include "sdl.h"

#include <Limelight.h>

#include <QtMath>
#include <cfloat>
#include <cmath>

// The host captures audio on its own clock, which drifts against the clock of our audio
// device (by hundreds of ppm while NTP slews the host clock). We follow it by resampling
// so that the lowest point of SDL's queue stays at TARGET_MIN_QUEUED_MS. That must exceed
// one burst of packets from the host, which is 21.3 ms at a PipeWire quantum of 1024.
static constexpr double TARGET_MIN_QUEUED_MS = 28;
static constexpr int PREFILL_MS = 40;
static constexpr double MAX_BUFFERED_MS = 120;
static constexpr Uint32 RATE_WINDOW_MS = 1000;
static constexpr double RATE_GAIN_PER_MS = 0.0001;
static constexpr double MAX_RATE_ADJUSTMENT = 0.001;

// Kaiser-windowed sinc interpolator
static constexpr int KERNEL_TAPS = 32;
static constexpr int KERNEL_PHASES = 256;
static constexpr double KERNEL_BETA = 8.0;

static double besselI0(double x)
{
    double sum = 1, term = 1;
    for (int i = 1; term > sum * 1e-12; i++) {
        term *= (x / (2 * i)) * (x / (2 * i));
        sum += term;
    }
    return sum;
}

static std::vector<float> createResampleKernel()
{
    // One extra phase allows interpolation between adjacent phases
    std::vector<float> kernel((KERNEL_PHASES + 1) * KERNEL_TAPS);

    for (int phase = 0; phase <= KERNEL_PHASES; phase++) {
        double taps[KERNEL_TAPS];
        double sum = 0;

        for (int i = 0; i < KERNEL_TAPS; i++) {
            double x = i - (KERNEL_TAPS / 2 - 1) - (double)phase / KERNEL_PHASES;
            double w = x / (KERNEL_TAPS / 2);
            double sinc = x == 0 ? 1 : std::sin(M_PI * x) / (M_PI * x);
            taps[i] = sinc * besselI0(KERNEL_BETA * std::sqrt(SDL_max(0.0, 1 - w * w)));
            sum += taps[i];
        }

        for (int i = 0; i < KERNEL_TAPS; i++) {
            kernel[phase * KERNEL_TAPS + i] = (float)(taps[i] / sum);
        }
    }

    return kernel;
}

SdlAudioRenderer::SdlAudioRenderer()
    : m_AudioDevice(0),
      m_AudioBuffer(nullptr),
      m_MinQueuedMs(DBL_MAX),
      m_WindowMs(0),
      m_PlaybackRate(1),
      m_ResamplePosition(0),
      m_ResampleKernel(createResampleKernel())
{
    SDL_assert(!SDL_WasInit(SDL_INIT_AUDIO));

    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_AUDIO) failed: %s",
                     SDL_GetError());
        SDL_assert(SDL_WasInit(SDL_INIT_AUDIO));
    }
}

bool SdlAudioRenderer::prepareForPlayback(const OPUS_MULTISTREAM_CONFIGURATION* opusConfig)
{
    SDL_AudioSpec want, have;

    SDL_zero(want);
    want.freq = opusConfig->sampleRate;
    want.format = AUDIO_F32SYS;
    want.channels = opusConfig->channelCount;

    // On PulseAudio systems, setting a value too small can cause underruns for other
    // applications sharing this output device. We impose a floor of 480 samples (10 ms)
    // to mitigate this issue. Otherwise, we will buffer up to 3 frames of audio which
    // is 15 ms at regular 5 ms frames and 30 ms at 10 ms frames for slow connections.
    // The buffering helps avoid audio underruns due to network jitter.
    want.samples = SDL_max(480, opusConfig->samplesPerFrame * 3);

    m_FrameDurationMs = opusConfig->samplesPerFrame / (opusConfig->sampleRate / 1000);
    m_FrameSize = opusConfig->samplesPerFrame *
                  opusConfig->channelCount *
                  getAudioBufferSampleSize();
    m_ChannelCount = opusConfig->channelCount;
    m_BytesPerMs = opusConfig->sampleRate * m_ChannelCount * getAudioBufferSampleSize() / 1000.0;

    // Start with silent history for the resampling kernel
    m_ResampleInput.assign((KERNEL_TAPS - 1) * m_ChannelCount, 0.0f);

    m_AudioDevice = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (m_AudioDevice == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to open audio device: %s",
                     SDL_GetError());
        return false;
    }

    m_AudioBuffer = SDL_malloc(m_FrameSize);
    if (m_AudioBuffer == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to allocate audio buffer");
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Desired audio buffer: %u samples (%u bytes)",
                want.samples,
                want.samples * want.channels * getAudioBufferSampleSize());

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Obtained audio buffer: %u samples (%u bytes)",
                have.samples,
                have.size);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "SDL audio driver: %s",
                SDL_GetCurrentAudioDriver());

    // Start playback
    SDL_PauseAudioDevice(m_AudioDevice, 0);

    return true;
}

SdlAudioRenderer::~SdlAudioRenderer()
{
    if (m_AudioDevice != 0) {
        // Stop playback
        SDL_PauseAudioDevice(m_AudioDevice, 1);
        SDL_CloseAudioDevice(m_AudioDevice);
    }

    if (m_AudioBuffer != nullptr) {
        SDL_free(m_AudioBuffer);
    }

    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    SDL_assert(!SDL_WasInit(SDL_INIT_AUDIO));
}

void* SdlAudioRenderer::getAudioBuffer(int*)
{
    return m_AudioBuffer;
}

void SdlAudioRenderer::updatePlaybackRate(double queuedMs)
{
    // The queue only grows when we submit, so the level seen just before each
    // submission includes every low point between bursts of packets.
    m_MinQueuedMs = SDL_min(m_MinQueuedMs, queuedMs);
    m_WindowMs += m_FrameDurationMs;
    if (m_WindowMs < RATE_WINDOW_MS) {
        return;
    }

    double adjustment = (m_MinQueuedMs - TARGET_MIN_QUEUED_MS) * RATE_GAIN_PER_MS;
    m_PlaybackRate = 1 + SDL_clamp(adjustment, -MAX_RATE_ADJUSTMENT, MAX_RATE_ADJUSTMENT);
    m_MinQueuedMs = DBL_MAX;
    m_WindowMs = 0;
}

void SdlAudioRenderer::resample(const float* samples, int frames)
{
    m_ResampleInput.insert(m_ResampleInput.end(), samples, samples + frames * m_ChannelCount);
    m_ResampleOutput.clear();

    int availableFrames = (int)(m_ResampleInput.size() / m_ChannelCount);
    while ((int)m_ResamplePosition + KERNEL_TAPS <= availableFrames) {
        int firstFrame = (int)m_ResamplePosition;
        double phase = (m_ResamplePosition - firstFrame) * KERNEL_PHASES;
        int phaseIndex = (int)phase;
        float phaseFraction = (float)(phase - phaseIndex);
        const float* kernel = &m_ResampleKernel[phaseIndex * KERNEL_TAPS];
        const float* input = &m_ResampleInput[firstFrame * m_ChannelCount];

        for (int channel = 0; channel < m_ChannelCount; channel++) {
            float value = 0;
            for (int i = 0; i < KERNEL_TAPS; i++) {
                float tap = kernel[i] + (kernel[i + KERNEL_TAPS] - kernel[i]) * phaseFraction;
                value += tap * input[i * m_ChannelCount + channel];
            }
            m_ResampleOutput.push_back(value);
        }

        m_ResamplePosition += m_PlaybackRate;
    }

    int consumedFrames = (int)m_ResamplePosition;
    m_ResampleInput.erase(m_ResampleInput.begin(),
                          m_ResampleInput.begin() + consumedFrames * m_ChannelCount);
    m_ResamplePosition -= consumedFrames;
}

bool SdlAudioRenderer::submitAudio(int bytesWritten)
{
    if (bytesWritten == 0) {
        // Nothing to do
        return true;
    }

    // Our device may enter a permanent error status upon removal, so we need
    // to recreate the audio device to pick up the new default audio device.
    if (SDL_GetAudioDeviceStatus(m_AudioDevice) == SDL_AUDIO_STOPPED) {
        return false;
    }

    double queuedMs = SDL_GetQueuedAudioSize(m_AudioDevice) / m_BytesPerMs;
    int pendingMs = LiGetPendingAudioDuration();

    // Drop audio only if the total latency is too high. Packets that arrive together
    // after a network stall must be kept to refill SDL's queue.
    if (queuedMs + pendingMs > MAX_BUFFERED_MS) {
        return true;
    }

    if (queuedMs == 0) {
        // We're starting playback or the queue ran dry. Rebuild our safety margin at once
        // rather than underrunning again on each following burst of packets.
        int silenceMs = SDL_max(0, PREFILL_MS - pendingMs);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Audio queue is empty - adding %d ms of silence",
                    silenceMs);

        std::vector<Uint8> silence((size_t)(silenceMs * m_BytesPerMs));
        if (!silence.empty() && SDL_QueueAudio(m_AudioDevice, silence.data(), (Uint32)silence.size()) < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to queue silence: %s",
                         SDL_GetError());
            return false;
        }

        m_MinQueuedMs = DBL_MAX;
        m_WindowMs = 0;
    }
    else {
        updatePlaybackRate(queuedMs);
    }

    int frames = bytesWritten / (m_ChannelCount * getAudioBufferSampleSize());
    resample((const float*)m_AudioBuffer, frames);

    if (SDL_QueueAudio(m_AudioDevice, m_ResampleOutput.data(),
                       (Uint32)(m_ResampleOutput.size() * sizeof(float))) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to queue audio sample: %s",
                     SDL_GetError());
        return false;
    }

    return true;
}

IAudioRenderer::AudioFormat SdlAudioRenderer::getAudioBufferFormat()
{
    return AudioFormat::Float32NE;
}
