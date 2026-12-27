/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "AHAL_StreamAlsaMonoPipe"
#include <Log.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <optional>

#include <media/AidlConversionCppNdk.h>

#include "core-impl/StreamAlsaMonoPipe.h"

using aidl::android::hardware::audio::common::getChannelCount;

namespace aidl::android::hardware::audio::core {

namespace {

// What a recording read from its PCM, logged when its capture thread ends: for each channel the PCM
// delivers, before they are reduced to the stream's, the loudest sample, the constant offset and the
// sound around it, and the offset and sound of the mean of the first two channels, which a mono
// recording keeps. A built-in microphone that records nothing (#514: a 4-channel SOF DMIC PCM whose
// loudest samples reached 0 dBFS) can then be told apart: digital silence, a level too low, an
// offset with no sound, a microphone on channels the stream does not keep, or two channels that
// cancel in the mono mix.
class CaptureLog {
  public:
    CaptureLog(size_t idx, enum pcm_format format, unsigned int channels)
        : mIdx(idx), mFormat(format), mLevels(channels) {}
    ~CaptureLog() {
        if (mLevels.frames == 0) return;
        LOG(INFO) << "inputIoThread[" << mIdx << "]: " << mLevels.frames
                  << " frames read, per PCM channel peak/offset/sound in dBFS:"
                  << alsa::captureLevelsToString(mLevels);
    }
    void add(const void* data, size_t frames) {
        alsa::updateCaptureLevels(data, mFormat, frames, &mLevels);
    }

  private:
    const size_t mIdx;
    const enum pcm_format mFormat;
    alsa::CaptureLevels mLevels;
};

}  // namespace

StreamAlsaMonoPipe::StreamAlsaMonoPipe(StreamContext* context, const Metadata& metadata,
                                       int readWriteRetries)
    : StreamAlsaBase(context, metadata, readWriteRetries) {}

StreamAlsaMonoPipe::~StreamAlsaMonoPipe() {
    cleanupWorker();
}

::android::NBAIO_Format StreamAlsaMonoPipe::getPipeFormat() const {
    const audio_format_t audioFormat = VALUE_OR_FATAL(
            aidl2legacy_AudioFormatDescription_audio_format_t(getContext().getFormat()));
    const int channelCount = getChannelCount(getContext().getChannelLayout());
    return ::android::Format_from_SR_C(getContext().getSampleRate(), channelCount, audioFormat);
}

::android::sp<::android::MonoPipe> StreamAlsaMonoPipe::makeSink(bool writeCanBlock) {
    const ::android::NBAIO_Format format = getPipeFormat();
    // A recording pipe holds several buffers: when the reader is late, the capture thread writing
    // into a full pipe sleeps, nobody reads the sound card meanwhile and it overruns (#72).
    const size_t pipeFrames = mIsInput ? kInputPipeBuffers * mBufferSizeFrames : mBufferSizeFrames;
    auto sink = ::android::sp<::android::MonoPipe>::make(pipeFrames, format, writeCanBlock);
    const ::android::NBAIO_Format offers[1] = {format};
    size_t numCounterOffers = 0;
    ssize_t index = sink->negotiate(offers, 1, nullptr, numCounterOffers);
    LOG_IF(FATAL, index != 0) << __func__ << ": Negotiation for the sink failed, index = " << index;
    return sink;
}

::android::sp<::android::MonoPipeReader> StreamAlsaMonoPipe::makeSource(::android::MonoPipe* pipe) {
    const ::android::NBAIO_Format format = getPipeFormat();
    const ::android::NBAIO_Format offers[1] = {format};
    auto source = ::android::sp<::android::MonoPipeReader>::make(pipe);
    size_t numCounterOffers = 0;
    ssize_t index = source->negotiate(offers, 1, nullptr, numCounterOffers);
    LOG_IF(FATAL, index != 0) << __func__
                              << ": Negotiation for the source failed, index = " << index;
    return source;
}

::android::status_t StreamAlsaMonoPipe::standby() {
    teardownIo();
    return ::android::OK;
}

::android::status_t StreamAlsaMonoPipe::start() {
    if (!mAlsaDeviceProxies.empty()) {
        // This is a resume after a pause.
        if (!mIsInput) mWatch.resume();
        return ::android::OK;
    }
    decltype(mAlsaDeviceProxies) alsaDeviceProxies;
    decltype(mSources) sources;
    decltype(mSinks) sinks;
    if (::android::status_t status = openDeviceProxies(&alsaDeviceProxies);
        status != ::android::OK) {
        return status;
    }
    if (!mIsInput) {
        // Playback goes straight to the sound card from the stream's worker: the write blocks until
        // the card has room, which paces the stream. The pipe and its thread added a buffer of
        // delay and, when full, dropped frames (#167).
        mAlsaDeviceProxies = std::move(alsaDeviceProxies);
        // A PCM that takes another format than the stream's (the Steam Deck's headphones take S32
        // only, #434) gets the data converted in transfer(): one buffer, for the largest write.
        mHwBuffer.assign(isHwConversionNeeded() ? mBufferSizeFrames * getHwFrameSizeBytes() : 0, 0);
        mLimiter.reset();
        mWatch.reset();
        return ::android::OK;
    }
    for (size_t i = 0; i < alsaDeviceProxies.size(); ++i) {
        auto sink = makeSink(mIsInput);  // Do not block the writer when it is on our thread.
        if (sink != nullptr) {
            sinks.push_back(sink);
        } else {
            return ::android::NO_INIT;
        }
        if (auto source = makeSource(sink.get()); source != nullptr) {
            sources.push_back(source);
        } else {
            return ::android::NO_INIT;
        }
    }
    mAlsaDeviceProxies = std::move(alsaDeviceProxies);
    mSources = std::move(sources);
    mSinks = std::move(sinks);
    mIoThreadIsRunning = true;
    for (size_t i = 0; i < mAlsaDeviceProxies.size(); ++i) {
        mIoThreads.emplace_back(
                mIsInput ? &StreamAlsaMonoPipe::inputIoThread : &StreamAlsaMonoPipe::outputIoThread,
                this, i);
    }
    return ::android::OK;
}

::android::status_t StreamAlsaMonoPipe::transfer(void* buffer, size_t frameCount,
                                                 size_t* actualFrameCount, int32_t* latencyMs) {
    if (mAlsaDeviceProxies.empty()) {
        LOG(FATAL) << __func__ << ": no opened devices";
        return ::android::NO_INIT;
    }
    const size_t bytesToTransfer = frameCount * mFrameSizeBytes;
    unsigned maxLatency = 0;
    if (mIsInput) {
        const size_t i = 0;  // For the input case, only support a single device.
        LOG(VERBOSE) << __func__ << ": reading from sink " << i;
        // The I/O thread hands the device's data over a whole buffer at a time: wait for it, for
        // up to two buffers, rather than filling the gap with silence at once (a dropout every
        // few hundred milliseconds in every recording).
        const auto deadline =
                std::chrono::steady_clock::now() +
                std::chrono::microseconds(2 * static_cast<int64_t>(mBufferSizeFrames) * 1000000 /
                                          mSampleRate);
        ssize_t framesRead = 0;
        while (true) {
            ssize_t framesOrError =
                    mSources[i]->read(static_cast<char*>(buffer) + framesRead * mFrameSizeBytes,
                                      frameCount - framesRead);
            LOG_IF(FATAL, framesOrError < 0) << "Error reading from the pipe: " << framesOrError;
            framesRead += framesOrError;
            if (framesRead >= static_cast<ssize_t>(frameCount) || !mIoThreadIsRunning ||
                std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            usleep(1000);
        }
        if (ssize_t framesMissing = static_cast<ssize_t>(frameCount) - framesRead;
            framesMissing > 0) {
            LOG(WARNING) << __func__ << ": incomplete data received, inserting " << framesMissing
                         << " frames of silence";
            memset(static_cast<char*>(buffer) + framesRead * mFrameSizeBytes, 0,
                   framesMissing * mFrameSizeBytes);
        }
        maxLatency = proxy_get_latency(mAlsaDeviceProxies[i].get());
    } else {
        alsa::applyGain(buffer, mGain, bytesToTransfer, mConfig.value().format, mConfig->channels);
        if (mConfig->format == PCM_FORMAT_FLOAT_LE) {
            mLimiter.process(static_cast<float*>(buffer), frameCount, mConfig->channels);
        }
        // The PCM is written in its own format: same frames, other bytes. The positions count
        // frames, so they need no correction.
        const void* hwData = buffer;
        size_t hwBytes = bytesToTransfer;
        if (isHwConversionNeeded()) {
            hwBytes = frameCount * getHwFrameSizeBytes();
            if (mHwBuffer.size() < hwBytes) mHwBuffer.resize(hwBytes);
            if (!alsa::convertPcm(buffer, mConfig->format, mConfig->channels, mHwBuffer.data(),
                                  mHwConfig->format, mHwConfig->channels, frameCount)) {
                LOG(WARNING) << __func__ << ": cannot convert format " << mConfig->format
                             << " channels " << mConfig->channels << " to format "
                             << mHwConfig->format << " channels " << mHwConfig->channels
                             << ", writing silence";
                memset(mHwBuffer.data(), 0, hwBytes);
            }
            hwData = mHwBuffer.data();
        }
        // Digital silence (AudioFlinger writes zeros while no track plays) running dry is no gap.
        const auto* bytes = static_cast<const uint8_t*>(buffer);
        const bool hasSound =
                std::any_of(bytes, bytes + bytesToTransfer, [](uint8_t byte) { return byte != 0; });
        for (size_t i = 0; i < mAlsaDeviceProxies.size(); ++i) {
            // The first PCM is watched; a stream plays on one.
            struct pcm* watched = i == 0 ? mAlsaDeviceProxies[i].get()->pcm : nullptr;
            mWatch.beforeWrite(watched, hasSound);
            const auto writeStart = std::chrono::steady_clock::now();
            const int ret = proxy_write_with_retries(mAlsaDeviceProxies[i].get(), hwData, hwBytes,
                                                     mReadWriteRetries);
            if (i == 0) {
                mWatch.afterWrite(watched,
                                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - writeStart)
                                          .count(),
                                  static_cast<unsigned int>(mSampleRate));
            }
            if (ret != 0) {
                LOG(WARNING) << __func__ << ": write failed for device " << i << ": " << ret;
                // A card that refuses the data no longer paces the stream: wait a buffer's time.
                usleep(static_cast<useconds_t>(frameCount * 1000000 / mSampleRate));
            }
            maxLatency = std::max(maxLatency, proxy_get_latency(mAlsaDeviceProxies[i].get()));
        }
    }
    *actualFrameCount = frameCount;
    maxLatency = std::min(maxLatency, static_cast<unsigned>(std::numeric_limits<int32_t>::max()));
    *latencyMs = maxLatency;
    return ::android::OK;
}

void StreamAlsaMonoPipe::shutdown() {
    teardownIo();
}

void StreamAlsaMonoPipe::inputIoThread(size_t idx) {
#if defined(__ANDROID__)
    setWorkerThreadPriority(pthread_gettid_np(pthread_self()));
    const std::string threadName = (std::string("in_") + std::to_string(idx)).substr(0, 15);
    pthread_setname_np(pthread_self(), threadName.c_str());
#endif
    // Read one ALSA period at a time, not the whole buffer: a read of the whole buffer only returns
    // once the sound card has filled it, and any delay after that overran it (a stutter in every
    // recording on an HDA laptop, #72).
    const size_t periodFrames = proxy_get_period_size(mAlsaDeviceProxies[idx].get());
    const size_t readFrames = periodFrames > 0 && periodFrames < mBufferSizeFrames
                                      ? periodFrames
                                      : mBufferSizeFrames;
    const size_t bufferSize = readFrames * mFrameSizeBytes;
    std::vector<char> buffer(bufferSize);
    // A PCM opened with a format or channel count other than the stream's is read as is and converted.
    const bool convert = isHwConversionNeeded();
    std::vector<char> hwBuffer(convert ? readFrames * getHwFrameSizeBytes() : 0);
    CaptureLog captureLog(idx, convert ? mHwConfig->format : mConfig->format,
                          convert ? mHwConfig->channels : mConfig->channels);
    while (mIoThreadIsRunning) {
        char* target = convert ? hwBuffer.data() : buffer.data();
        const size_t targetSize = convert ? hwBuffer.size() : bufferSize;
        int ret = proxy_read_with_retries(mAlsaDeviceProxies[idx].get(), target, targetSize,
                                          mReadWriteRetries);
        if (ret == 0) captureLog.add(target, readFrames);
        if (ret == 0 && convert) {
            alsa::convertPcm(hwBuffer.data(), mHwConfig->format, mHwConfig->channels, buffer.data(),
                             mConfig->format, mConfig->channels, readFrames);
        }
        if (ret == 0) {
            size_t bufferFramesWritten = 0;
            while (bufferFramesWritten < readFrames) {
                if (!mIoThreadIsRunning) return;
                ssize_t framesWrittenOrError =
                        mSinks[idx]->write(&buffer[bufferFramesWritten * mFrameSizeBytes],
                                           readFrames - bufferFramesWritten);
                if (framesWrittenOrError >= 0) {
                    bufferFramesWritten += framesWrittenOrError;
                } else {
                    LOG(WARNING) << __func__ << "[" << idx
                                 << "]: Error while writing into the pipe: "
                                 << framesWrittenOrError;
                }
            }
        } else {
            // Errors when the stream is being stopped are expected.
            LOG_IF(WARNING, mIoThreadIsRunning)
                    << __func__ << "[" << idx << "]: Error reading from ALSA: " << ret;
        }
    }
}

void StreamAlsaMonoPipe::outputIoThread(size_t idx) {
#if defined(__ANDROID__)
    setWorkerThreadPriority(pthread_gettid_np(pthread_self()));
    const std::string threadName = (std::string("out_") + std::to_string(idx)).substr(0, 15);
    pthread_setname_np(pthread_self(), threadName.c_str());
#endif
    const size_t bufferSize = mBufferSizeFrames * mFrameSizeBytes;
    std::vector<char> buffer(bufferSize);
    while (mIoThreadIsRunning) {
        ssize_t framesReadOrError = mSources[idx]->read(&buffer[0], mBufferSizeFrames);
        if (framesReadOrError > 0) {
            int ret = proxy_write_with_retries(mAlsaDeviceProxies[idx].get(), &buffer[0],
                                               framesReadOrError * mFrameSizeBytes,
                                               mReadWriteRetries);
            // Errors when the stream is being stopped are expected.
            LOG_IF(WARNING, ret != 0 && mIoThreadIsRunning)
                    << __func__ << "[" << idx << "]: Error writing into ALSA: " << ret;
        } else if (framesReadOrError == 0) {
            // MonoPipeReader does not have a blocking read, while use of std::condition_variable
            // requires use of a mutex. For now, just do a 1ms sleep. Consider using a different
            // pipe / ring buffer mechanism.
            if (mIoThreadIsRunning) usleep(1000);
        } else {
            LOG(WARNING) << __func__ << "[" << idx
                         << "]: Error while reading from the pipe: " << framesReadOrError;
        }
    }
}

void StreamAlsaMonoPipe::teardownIo() {
    mIoThreadIsRunning = false;
    if (!mIsInput) {
        // What the limiter did while the stream played, when it had anything to do, and what the
        // PCM went through (#603).
        if (const std::string report = mLimiter.report(); !report.empty()) {
            LOG(INFO) << __func__ << ": " << report;
        }
        const std::optional<float> loudest =
                mConfig->format == PCM_FORMAT_FLOAT_LE ? std::optional<float>(mLimiter.loudest())
                                                       : std::nullopt;
        if (const std::string report = mWatch.report(loudest); !report.empty()) {
            LOG(INFO) << __func__ << ": " << report;
        }
        mLimiter.reset();
        mWatch.reset();
    }
    if (mIsInput) {
        LOG(DEBUG) << __func__ << ": shutting down pipes";
        for (auto& sink : mSinks) {
            sink->shutdown(true);
        }
    }
    LOG(DEBUG) << __func__ << ": stopping PCM streams";
    for (const auto& proxy : mAlsaDeviceProxies) {
        proxy_stop(proxy.get());
    }
    LOG(DEBUG) << __func__ << ": joining threads";
    for (auto& thread : mIoThreads) {
        if (thread.joinable()) thread.join();
    }
    mIoThreads.clear();
    LOG(DEBUG) << __func__ << ": closing PCM devices";
    mAlsaDeviceProxies.clear();
    mSources.clear();
    mSinks.clear();
}

}  // namespace aidl::android::hardware::audio::core
