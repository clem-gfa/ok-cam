/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// AudioFlac.h — lossless FLAC recording of the 64 microphone channels.
//
// FLAC holds at most 8 channels per stream, so a segment is written as 8 files of 8 channels:
//     <session>_000_ch01-08.flac, <session>_000_ch09-16.flac, ... <session>_000_ch57-64.flac     (file k = microphones 8k+1 .. 8k+8, in order)
// Each file is produced by its own `ffmpeg` process (native FLAC encoder, 8 channels, 16 or 24 bit, the file's sample rate) that
// receives its 8 channels as raw PCM on a pipe: FlacFanoutSink splits the interleaved 64-channel frames of AudioCapture into the
// 8 groups. The CSV of the segment (<session>_000.csv) is the same as for WAV (first_frame = sample index in each of the 8 files).
//
// Size: FLAC removes what the noise floor does not use, and a long predictor removes what the decimation filter does not let through
// (the band above ~80 kHz is almost empty). Measured on the repo's PDM chain model (8 channels, quiet scene), 24 bit: ffmpeg's level 5
// gives 69.8 % of the PCM, level 8 67.3 %, and level 5 with a prediction order of 32 (levinson, one pass) 60.1 % for about the same
// CPU (~75 % of a core for the 64 channels on a 2.1 GHz Xeon): that is the default here. WavPack, tried against it, stays at 70 %.
// Real microphones will differ, compare file sizes.
// The files carry Vorbis comments (time_reference = samples from the FPGA clock origin, fpga_tick_hz, channels...); editors do not
// read a BWF TimeReference from FLAC, so use the CSV (scripts/align_audio_video.py) to line audio and video up.
//
// Header-only. Needs ffmpeg with the `flac` encoder (any usual build).

#pragma once

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include "AudioStream.h"
#include "FfmpegUtil.h"

namespace okcli {

constexpr int kFlacChannelsPerFile = 8;
constexpr int kFlacFiles = kAudioChannels / kFlacChannelsPerFile;       // 8

// Splits interleaved frames (64 channels of `bytesPerSample` bytes) into 8 groups of 8 channels (still interleaved inside a group).
inline void flacSplitChannels(const uint8_t* in, std::size_t frames, int bytesPerSample, std::vector<uint8_t> out[kFlacFiles]) {
    const std::size_t groupBytes = std::size_t(kFlacChannelsPerFile) * bytesPerSample;
    for (int g = 0; g < kFlacFiles; g++) {
        out[g].resize(frames * groupBytes);
        for (std::size_t i = 0; i < frames; i++)
            std::memcpy(&out[g][i * groupBytes], in + (i * kAudioChannels + std::size_t(g) * kFlacChannelsPerFile) * bytesPerSample, groupBytes);
    }
}

// Whether the ffmpeg at `ffmpeg` can write FLAC ("" = ok, otherwise why not).
inline std::string ffmpegFlacProblem(const std::string& ffmpeg) {
    const std::string path = video_detail::ffmpegPathOrDefault(ffmpeg);
    auto probe = video_detail::encoderProbe(path);
    if (probe.wait_for(std::chrono::seconds(10)) != std::future_status::ready) return "ffmpeg did not answer";
    const std::string enc = probe.get();
    if (!video_detail::hasEncoderList(enc))
        return "ffmpeg not found (looked for \"" + path + "\"): install it, add it to the PATH or locate it (FLAC recording needs ffmpeg)";
    if (enc.find(" flac ") == std::string::npos) return "this ffmpeg has no FLAC encoder";
    return "";
}

class FlacFanoutSink : public IAudioFileSink {
public:
    // The encoder settings (ffmpeg options): level 5 with a 32nd-order predictor, see the header comment.
    // -frame_size 4096 is essential: without it ffmpeg picks 16384 samples per block at these sample rates, i.e. frames of up to ~270 KB for
    // 8 channels x 24 bit, and ffmpeg's OWN FLAC reader (flac demuxer / parser) then returns no audio at all for such files (libFLAC reads
    // them fine): every ffmpeg-based player or editor shows silence or an empty file, precisely for the noisy / loud channel groups.
    // With 4096 (the libFLAC default) frames stay under ~100 KB and every decoder reads them; the cost is 0.2 % in size.
    static const char* defaultEncoderArgs() { return "-compression_level 5 -lpc_type levinson -lpc_passes 1 -max_prediction_order 32 -frame_size 4096"; }

    FlacFanoutSink(const AudioFlacParams& p, const std::string& ffmpeg, const std::string& encoderArgs = defaultEncoderArgs()) : m_bytes(p.bits / 8) {
        if (p.bits != 16 && p.bits != 24) throw std::runtime_error("FLAC: 16 or 24 bits only");
        for (int g = 0; g < kFlacFiles; g++) {
            char name[32];
            std::snprintf(name, sizeof name, "_ch%02d-%02d", g * kFlacChannelsPerFile + 1, (g + 1) * kFlacChannelsPerFile);
            m_paths[g] = p.base + name + ".flac";
            m_logs[g] = p.base + name + "_ffmpeg.log";
            char tags[420];
            std::snprintf(tags, sizeof tags,
                          " -metadata comment=\"okCameraApp CEA-DARWIN; microphones %d-%d; time_reference is in samples from the FPGA clock origin; "
                          "fpga_tick_hz=99960000\" -metadata time_reference=%llu -metadata date=%s -metadata encoded_by=\"CEA - DARWIN\"",
                          g * kFlacChannelsPerFile + 1, (g + 1) * kFlacChannelsPerFile, (unsigned long long)p.timeReference,
                          p.originationDate.empty() ? "unknown" : p.originationDate.c_str());
            char head[200];
            std::snprintf(head, sizeof head, " -hide_banner -loglevel warning -y -f %s -ar %u -ac 8 -i - -c:a flac ",
                          p.bits == 24 ? "s24le" : "s16le", p.sampleRate);
            const std::string encArgs = encoderArgs;
            const std::string cmd = video_detail::quote(ffmpeg) + head + encArgs + tags + " " + video_detail::quote(m_paths[g]) + " 2> " + video_detail::quote(m_logs[g]);
#ifdef _WIN32
            m_pipe[g] = video_detail::openPipe(cmd, "wb");
#else
            m_pipe[g] = video_detail::openPipe(cmd, "w");
#endif
            if (!m_pipe[g]) {
                closeAll();
                throw std::runtime_error("cannot start ffmpeg for the FLAC files (" + ffmpeg + ")");
            }
        }
    }
    ~FlacFanoutSink() override { try { close(); } catch (...) {} }

    void write(const uint8_t* data, std::size_t n) override {
        const std::size_t frameBytes = std::size_t(kAudioChannels) * m_bytes;
        if (n % frameBytes != 0) throw std::runtime_error("FLAC: partial frame");
        flacSplitChannels(data, n / frameBytes, m_bytes, m_part);
        for (int g = 0; g < kFlacFiles; g++)
            if (!m_pipe[g] || std::fwrite(m_part[g].data(), 1, m_part[g].size(), m_pipe[g]) != m_part[g].size())
                throw std::runtime_error("an ffmpeg FLAC encoder stopped accepting data (see " + m_logs[g] + ")");
    }
    void overwrite(uint64_t, const uint8_t*, std::size_t) override {}      // no header to patch: ffmpeg finalises the files
    void close() override {
        bool ok = true;
        std::string which;
        for (int g = 0; g < kFlacFiles; g++) {
            if (!m_pipe[g]) continue;
            std::fflush(m_pipe[g]);
            const int rc = video_detail::closePipe(m_pipe[g]);         // waits until ffmpeg has finished the file
            m_pipe[g] = nullptr;
            std::error_code ec;
            if (rc != 0) { ok = false; which = m_logs[g]; }
            else if (std::filesystem::file_size(m_logs[g], ec) == 0) std::filesystem::remove(m_logs[g], ec);   // nothing to report
        }
        if (!ok) throw std::runtime_error("an ffmpeg FLAC encoder failed (see " + which + ")");
    }

private:
    void closeAll() {
        for (int g = 0; g < kFlacFiles; g++)
            if (m_pipe[g]) { video_detail::closePipe(m_pipe[g]); m_pipe[g] = nullptr; }
    }
    int m_bytes;
    FILE* m_pipe[kFlacFiles] = {nullptr};
    std::string m_paths[kFlacFiles], m_logs[kFlacFiles];
    std::vector<uint8_t> m_part[kFlacFiles];
};

// Factory for AudioCapture::startRecording(..., format.flac = true, defaultAudioFlacFactory(ffmpegPath)).
inline AudioFlacSinkFactory defaultAudioFlacFactory(const std::string& ffmpegPath = "", const std::string& encoderArgs = FlacFanoutSink::defaultEncoderArgs()) {
    const std::string ffmpeg = video_detail::ffmpegPathOrDefault(ffmpegPath);
    return [ffmpeg, encoderArgs](const AudioFlacParams& p) -> std::unique_ptr<IAudioFileSink> { return std::make_unique<FlacFanoutSink>(p, ffmpeg, encoderArgs); };
}

}  // namespace okcli
