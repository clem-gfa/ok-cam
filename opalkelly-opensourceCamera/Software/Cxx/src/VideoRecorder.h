/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// VideoRecorder.h — records the captured video frames (packed RGB, 8 bit) to a file, alongside the audio recording.
//
// writeFrame() is called by the capture thread for every frame it reads: it only copies the frame into a queue and
// returns, so recording never slows the capture. A writer thread opens the output on the first frame (the frame size is then
// known), writes the frames and, when the queue is full (disk or encoder too slow), DROPS frames (counted) instead of waiting.
//
// Output, chosen automatically (codec "auto") or by name:
//   h264  : H.264 in an .mp4 through `ffmpeg` (libx264, ultrafast, CRF 20): ~10-20x smaller than raw, light on the CPU
//   mjpeg : Motion-JPEG .avi through ffmpeg (if libx264 is missing)
//   ffv1  : lossless .mkv through ffmpeg
//   raw   : headerless 8-bit RGB frames (.rgb24), no external program. ~190 MB/s at 1080p30: only for fast disks.
// ffmpeg is looked up as `ffmpeg` (PATH) or the OKCAM_FFMPEG environment variable / VideoRecorderOptions::ffmpegPath.
//
// Time: the mp4 starts with a TIMECODE (a "tmcd" track, HH:MM:SS:FF) taken from the FPGA clock, the same origin as the BWF
// TimeReference of the audio WAV files (AudioStream.h), so that an editor lines audio and video up by timecode. The frame rate
// written in the file is the one MEASURED from the frame-start counter of the gateware (the camera clock is not exactly 30 Hz),
// and a frame dropped because the encoder / disk could not keep up is replaced by a copy of the previous one (up to
// `holdDropped` in a row, counted in VideoStats::framesHeld), so that the length of the file stays the real time. Frames lost
// BEFORE the recorder (the PC not reading every frame) are not seen by the file: they show as jumps of sof_count in the CSV.
//
// Every recording also gets a CSV with one row per written frame (<session>_video.csv: frame, host_ms since the start,
// and the FPGA timebase the audio side knew when the PC read the frame: latest audio packet timestamp, video frame-start
// counter and timestamp) and a text file describing the format, so that the video can be aligned with the audio files
// (<session>_NNN.wav + .csv written by AudioCapture), which carry the same FPGA clock. The PC does not learn from the
// hardware which frame start a given frame came from: the counter tells the order of frame starts, the offset between a
// frame and its frame start (a constant pipeline latency of a few frames) is calibrated once with a visible + audible event.
//
// Header-only, no dependency on the FrontPanel API.

#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <map>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace okcli {

constexpr std::size_t kVideoDefaultMaxQueuedBytes = std::size_t(256) << 20;

// What the audio side knew when the PC read the frame (see the header comment).
struct VideoSync {
    bool valid = false;
    uint64_t audioTs = 0;       // FPGA clock (ticks of 99.96 MHz) of the latest audio packet
    uint32_t sofCount = 0;      // video frame starts the gateware had counted
    uint64_t sofTs = 0;         // FPGA clock of the latest video frame start
    uint32_t audioSeq = 0;
};

class IVideoSink {
public:
    virtual ~IVideoSink() = default;
    virtual bool write(const uint8_t* rgb, std::size_t bytes, std::string& err) = 0;
    virtual bool close(std::string& err) = 0;
    virtual std::string path() const = 0;
};

// How the video is encoded (see VideoRecorderOptions for the meaning).
struct VideoEncodeSettings {
    std::string ffmpegPath;
    int crf = 20;
    std::string x264Preset = "ultrafast";
    int scalePercent = 100;
    std::string timecode;       // "HH:MM:SS:FF" of the first frame on the FPGA clock (empty: none)
    std::string comment;        // metadata written in the file (clock, first frame start...)
};

// Creates the sink of one file ("part"): `base` is the path without extension; `fps` is the rate of the frames written.
using VideoSinkFactory = std::function<std::unique_ptr<IVideoSink>(
    const std::string& base, int width, int height, double fps, const std::string& codec, const VideoEncodeSettings& enc,
    std::string& err)>;

struct VideoRecorderOptions {
    std::string codec = "auto";                 // auto | h264 | mjpeg | ffv1 | raw
    std::string ffmpegPath;                     // default: $OKCAM_FFMPEG or "ffmpeg"
    double fps = 30;                            // nominal rate of the camera (real timing: the CSV)
    // Size of the files (h264 / mjpeg; the raw codec ignores them):
    int crf = 20;                               // x264 quality: 18 near lossless ... 28 compact ... 35 small (higher = smaller, blurrier)
    std::string x264Preset = "ultrafast";       // ultrafast (light on the CPU) ... veryfast ... medium (smaller files, heavier)
    int scalePercent = 100;                     // picture size: 100, 75, 50, 25 ... (% of the width and of the height)
    int frameDivider = 1;                       // record 1 frame out of N (1 = all, 2 = half the frame rate...): all codecs
    // Time (see the header comment)
    double tickHz = 99.96e6;                    // FPGA clock of the VideoSync timestamps
    int latencyFrames = 0;                      // the first frame started this many frame starts before the PC read it (calibrated once)
    bool timecode = true;                       // write the start timecode + metadata (needs the audio timebase)
    int holdDropped = 5;                        // copies of the previous frame inserted per run of dropped frames (0 = none)
    std::size_t maxQueuedBytes = kVideoDefaultMaxQueuedBytes;
    VideoSinkFactory sinkFactory;               // tests: custom sinks
};

struct VideoStats {
    bool armed = false;               // recording requested (the file opens with the first frame)
    uint64_t framesWritten = 0;
    uint64_t framesDropped = 0;       // queue full: the encoder / disk could not keep up
    uint64_t framesHeld = 0;          // copies of the previous frame written in place of dropped ones (the timeline stays right)
    double   fps = 0;                 // rate written in the file (measured from the frame starts; the nominal one without audio timebase)
    std::string timecode;             // start timecode of the first file ("" if none)
    int parts = 0;                    // files opened (a new one starts when the frame size changes)
    std::string encoder;              // "h264 (ffmpeg)", "raw", ...
    std::string path;                 // current output file
    std::string error;                // why the recording stopped by itself
};

namespace video_detail {

inline std::string quote(const std::string& s) { return "\"" + s + "\""; }

// A command line for popen: on Windows cmd.exe strips the first and last quote of a line that contains several
inline std::string forShell(const std::string& cmd) {
#ifdef _WIN32
    return "\"" + cmd + "\"";
#else
    return cmd;
#endif
}

inline FILE* openPipe(const std::string& cmd, const char* mode) {
#ifdef _WIN32
    return _popen(forShell(cmd).c_str(), mode);
#else
    return popen(forShell(cmd).c_str(), mode);
#endif
}
inline int closePipe(FILE* f) {
#ifdef _WIN32
    return _pclose(f);
#else
    return pclose(f);
#endif
}

// ffmpeg executable: "ffmpeg" (PATH) unless a usual Windows install location has one
inline std::string findFfmpeg() {
#ifdef _WIN32
    std::vector<std::string> cands;
    for (const char* v : {"LOCALAPPDATA", "ProgramFiles", "ProgramData", "USERPROFILE"})
        if (const char* e = std::getenv(v)) {
            const std::string b = e;
            if (std::string(v) == "LOCALAPPDATA") cands.push_back(b + "\\Microsoft\\WinGet\\Links\\ffmpeg.exe");
            if (std::string(v) == "ProgramFiles") cands.push_back(b + "\\ffmpeg\\bin\\ffmpeg.exe");
            if (std::string(v) == "ProgramData") cands.push_back(b + "\\chocolatey\\bin\\ffmpeg.exe");
            if (std::string(v) == "USERPROFILE") cands.push_back(b + "\\scoop\\shims\\ffmpeg.exe");
        }
    cands.push_back("C:\\ffmpeg\\bin\\ffmpeg.exe");
    for (const auto& c : cands) { std::error_code ec; if (std::filesystem::exists(c, ec)) return c; }
#endif
    return "ffmpeg";
}

// "h264" / "mjpeg" / "ffv1" encoders ffmpeg offers ("" if ffmpeg cannot be run)
inline std::string ffmpegEncoders(const std::string& ffmpeg) {
    FILE* p = openPipe(quote(ffmpeg) + " -hide_banner -encoders 2>&1", "r");
    if (!p) return std::string();
    std::string out;
    char buf[512];
    while (std::fgets(buf, sizeof buf, p)) out += buf;
    closePipe(p);
    return out;
}

inline bool hasEncoderList(const std::string& probeOutput) { return probeOutput.find("Encoders:") != std::string::npos; }

// Probing ffmpeg (starting it just to list its encoders) takes from 0.1 s to several seconds on Windows (cmd.exe start-up,
// antivirus scan of the first run): it is done on a background thread, once per ffmpeg path, and the result is cached. The
// application asks for it at start-up (prefetchFfmpegProbe), so that "Record" does not wait for it.
inline std::shared_future<std::string> encoderProbe(const std::string& ffmpeg, bool refresh = false) {
    static std::mutex mx;
    static std::map<std::string, std::shared_future<std::string>> cache;
    std::lock_guard<std::mutex> l(mx);
    auto it = cache.find(ffmpeg);
    if (it != cache.end() && !refresh) return it->second;
    auto prom = std::make_shared<std::promise<std::string>>();
    std::shared_future<std::string> fut = prom->get_future().share();
    cache[ffmpeg] = fut;
    std::thread([prom, ffmpeg] { prom->set_value(ffmpegEncoders(ffmpeg)); }).detach();
    return fut;
}

inline std::string resolveCodec(const std::string& requested, const std::string& encoders) {
    const bool has264 = encoders.find("libx264") != std::string::npos;
    const bool hasMjpeg = encoders.find("mjpeg") != std::string::npos;
    const bool hasFfv1 = encoders.find("ffv1") != std::string::npos;
    if (requested == "raw") return "raw";
    if (requested == "h264") return has264 ? "h264" : "raw";
    if (requested == "mjpeg") return hasMjpeg ? "mjpeg" : "raw";
    if (requested == "ffv1") return hasFfv1 ? "ffv1" : "raw";
    return has264 ? "h264" : (hasMjpeg ? "mjpeg" : "raw");    // auto
}

inline const char* extensionFor(const std::string& codec) {
    if (codec == "h264") return ".mp4";
    if (codec == "mjpeg") return ".avi";
    if (codec == "ffv1") return ".mkv";
    return ".rgb24";
}

inline std::string ffmpegPathOrDefault(const std::string& given) {
    if (!given.empty()) return given;
    const char* env = std::getenv("OKCAM_FFMPEG");
    return (env && *env) ? env : findFfmpeg();
}

class RawSink : public IVideoSink {
public:
    explicit RawSink(const std::string& path) : m_path(path), m_f(path, std::ios::binary | std::ios::trunc) {
        if (!m_f) throw std::runtime_error("cannot create " + path);
    }
    bool write(const uint8_t* rgb, std::size_t bytes, std::string& err) override {
        m_f.write(reinterpret_cast<const char*>(rgb), std::streamsize(bytes));
        if (!m_f) { err = "disk write failed (disk full?)"; return false; }
        return true;
    }
    bool close(std::string& err) override {
        m_f.close();
        if (m_f.fail()) { err = "closing " + m_path + " failed"; return false; }
        return true;
    }
    std::string path() const override { return m_path; }

private:
    std::string m_path;
    std::ofstream m_f;
};

class FfmpegSink : public IVideoSink {
public:
    FfmpegSink(const std::string& path, const std::string& logPath, int w, int h, double fps, const std::string& codec,
               const VideoEncodeSettings& settings)
        : m_path(path) {
        const std::string& ffmpeg = settings.ffmpegPath;
        const int crf = std::max(0, std::min(51, settings.crf));
        // width and height: the requested share, rounded down to an even number (yuv420 needs it)
        char vf[160];
        std::snprintf(vf, sizeof vf, " -vf \"scale=trunc(iw*%g/2)*2:trunc(ih*%g/2)*2\"",
                      std::max(1, std::min(100, settings.scalePercent)) / 100.0, std::max(1, std::min(100, settings.scalePercent)) / 100.0);
        std::string enc;
        if (codec == "h264") enc = "-c:v libx264 -preset " + settings.x264Preset + " -crf " + std::to_string(crf) + " -pix_fmt yuv420p" + vf;
        else if (codec == "mjpeg") enc = "-c:v mjpeg -q:v " + std::to_string(std::max(2, std::min(31, 2 + (crf - 18) * 3 / 4))) + vf;   // crf 18 -> 2, 28 -> 9, 35 -> 14
        else enc = std::string("-c:v ffv1 -level 3") + vf;
        if (!settings.timecode.empty() && codec == "h264") enc += " -timecode " + settings.timecode;       // mp4: "tmcd" track
        if (!settings.comment.empty()) enc += " -metadata comment=\"" + settings.comment + "\"";
        char head[256];
        std::snprintf(head, sizeof head, " -hide_banner -loglevel warning -y -f rawvideo -pix_fmt rgb24 -video_size %dx%d -framerate %g -i - ",
                      w, h, fps);
        const std::string cmd = quote(ffmpeg) + head + enc + " " + quote(path) + " 2> " + quote(logPath);
#ifdef _WIN32
        m_pipe = openPipe(cmd, "wb");      // binary: the frames must not be altered by newline translation
#else
        m_pipe = openPipe(cmd, "w");       // glibc popen() accepts only "r" / "w"
#endif
        if (!m_pipe) throw std::runtime_error("cannot start ffmpeg (" + ffmpeg + ")");
    }
    ~FfmpegSink() override { std::string e; close(e); }
    bool write(const uint8_t* rgb, std::size_t bytes, std::string& err) override {
        if (!m_pipe) { err = "ffmpeg is not running"; return false; }
        if (std::fwrite(rgb, 1, bytes, m_pipe) != bytes) { err = "ffmpeg stopped accepting frames (see the _ffmpeg.log file)"; return false; }
        return true;
    }
    bool close(std::string& err) override {
        if (!m_pipe) return true;
        std::fflush(m_pipe);
        const int rc = closePipe(m_pipe);      // waits for ffmpeg to finish the file
        m_pipe = nullptr;
        if (rc != 0) { err = "ffmpeg exited with an error (see the _ffmpeg.log file)"; return false; }
        return true;
    }
    std::string path() const override { return m_path; }

private:
    std::string m_path;
    FILE* m_pipe = nullptr;
};

inline std::unique_ptr<IVideoSink> defaultSink(const std::string& base, int w, int h, double fps, const std::string& codec,
                                               const VideoEncodeSettings& enc, std::string& err) {
    try {
        const std::string path = base + extensionFor(codec);
        if (codec == "raw") return std::make_unique<RawSink>(path);
        return std::make_unique<FfmpegSink>(path, base + "_ffmpeg.log", w, h, fps, codec, enc);
    } catch (const std::exception& e) {
        err = e.what();
        return nullptr;
    }
}

}  // namespace video_detail

// Starts the (slow) ffmpeg probe in the background: call it when the application starts and whenever the ffmpeg path changes.
inline void prefetchFfmpegProbe(const std::string& ffmpegPath = "") {
    video_detail::encoderProbe(video_detail::ffmpegPathOrDefault(ffmpegPath));
}

// True if `dir` has room for a video recording of the given codec (a few minutes at least).
inline bool videoDiskSpaceOk(const std::string& dir, const std::string& codec, std::string& why) {
    std::error_code ec;
    const auto info = std::filesystem::space(dir, ec);
    if (ec) { why = "cannot query the free space of " + dir + ": " + ec.message(); return false; }
    const double need = (codec == "raw") ? 20e9 : 2e9;
    if (double(info.available) < need) {
        char b[200];
        std::snprintf(b, sizeof b, "not enough disk space in %s: %.1f GB free, %.0f GB wanted for %s video", dir.c_str(),
                      double(info.available) / 1e9, need / 1e9, codec == "raw" ? "raw" : "encoded");
        why = b;
        return false;
    }
    return true;
}

class VideoRecorder {
public:
    VideoRecorder() = default;
    ~VideoRecorder() { stop(); }
    VideoRecorder(const VideoRecorder&) = delete;
    VideoRecorder& operator=(const VideoRecorder&) = delete;

    // Arms the recording. Nothing is opened until the first frame arrives (its size is then known). Call from any thread.
    // Returns false (+ why) if the output folder is unusable.
    bool start(const std::string& dir, const std::string& session, VideoRecorderOptions options, std::string& why) {
        stop();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (!std::filesystem::is_directory(dir)) { why = "cannot use the folder " + dir; return false; }
        options.ffmpegPath = video_detail::ffmpegPathOrDefault(options.ffmpegPath);
        const bool customSink = static_cast<bool>(options.sinkFactory);
        std::string encoders;
        bool probePending = false;
        std::shared_future<std::string> probe;
        if (!customSink) {
            options.sinkFactory = video_detail::defaultSink;
            if (options.codec != "raw") {
                probe = video_detail::encoderProbe(options.ffmpegPath);
                // Answer at once when the probe is done (warmed up at start-up) or quick; if it is still running (first use
                // on a slow machine) do not freeze the caller: the writer thread waits for it and reports a problem as the
                // recording error.
                if (probe.wait_for(std::chrono::milliseconds(150)) == std::future_status::ready) {
                    encoders = probe.get();
                    if (!video_detail::hasEncoderList(encoders)) {          // ffmpeg may have been installed since: look again
                        probe = video_detail::encoderProbe(options.ffmpegPath, true);
                        if (probe.wait_for(std::chrono::seconds(10)) == std::future_status::ready) encoders = probe.get();
                    }
                    std::string reason;
                    if (!checkCodec(options, encoders, reason)) { why = reason; return false; }
                } else {
                    probePending = true;
                }
            }
        }
        {
            std::lock_guard<std::mutex> l(m_mx);
            m_opt = std::move(options);
            m_dir = dir;
            m_session = session;
            m_codec = customSink ? m_opt.codec : (probePending ? (m_opt.codec == "auto" ? "h264" : m_opt.codec) : video_detail::resolveCodec(m_opt.codec, encoders));
            m_probe = probePending ? probe : std::shared_future<std::string>();
            m_probePending = probePending;
            m_stats = VideoStats();
            m_framesOffered = 0;
            m_droppedSinceLast = 0;
            m_stats.armed = true;
            m_stats.encoder = m_codec == "raw" ? "raw RGB" : (m_codec + " (ffmpeg)");
            m_queue.clear();
            m_queuedBytes = 0;
            m_startTime = Clock::now();
            m_armed = true;
            m_stop = false;
        }
        m_thread = std::thread([this] { run(); });
        return true;
    }

    bool recording() const { std::lock_guard<std::mutex> l(m_mx); return m_armed; }
    std::string codec() const { std::lock_guard<std::mutex> l(m_mx); return m_codec; }
    VideoStats stats() const {
        std::lock_guard<std::mutex> l(m_mx);
        VideoStats s = m_stats;
        s.armed = m_armed;
        return s;
    }

    // Copies the frame (packed RGB, w*h*3 bytes) into the queue; never waits. False if dropped (queue full) or not recording.
    bool writeFrame(const uint8_t* rgb, int w, int h, const VideoSync& sync) {
        const std::size_t bytes = std::size_t(w) * std::size_t(h) * 3;
        std::unique_lock<std::mutex> l(m_mx);
        if (!m_armed) return false;
        if (m_opt.frameDivider > 1 && (m_framesOffered++ % uint64_t(m_opt.frameDivider)) != 0) return true;   // skipped on purpose, not a loss
        if (m_queuedBytes + bytes > m_opt.maxQueuedBytes) { m_stats.framesDropped++; m_droppedSinceLast++; return false; }
        Item it;
        if (!m_pool.empty()) { it.data = std::move(m_pool.back()); m_pool.pop_back(); }
        it.data.assign(rgb, rgb + bytes);
        it.w = w; it.h = h; it.sync = sync;
        it.droppedBefore = m_droppedSinceLast;
        m_droppedSinceLast = 0;
        it.hostMs = std::chrono::duration<double, std::milli>(Clock::now() - m_startTime).count();
        m_queuedBytes += bytes;
        m_queue.push_back(std::move(it));
        l.unlock();
        m_cv.notify_one();
        return true;
    }

    // Stops recording and waits until everything queued is written and the file(s) closed. Call from any thread.
    void stop() {
        {
            std::lock_guard<std::mutex> l(m_mx);
            m_stop = true;
        }
        m_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();
        std::lock_guard<std::mutex> l(m_mx);
        m_armed = false;
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Item {
        std::vector<uint8_t> data;
        int w = 0, h = 0;
        VideoSync sync;
        double hostMs = 0;
        int droppedBefore = 0;      // frames dropped by writeFrame() just before this one (queue full)
    };

    // Whether the encoders ffmpeg offers allow the requested codec. No silent fallback to raw RGB (~190 MB/s at 1080p30): if
    // the user did not ask for "raw", refuse instead.
    static bool checkCodec(const VideoRecorderOptions& opt, const std::string& encoders, std::string& why) {
        if (video_detail::resolveCodec(opt.codec, encoders) != "raw") return true;
        why = !video_detail::hasEncoderList(encoders)      // the shell's "not found" message, not ffmpeg's list
            ? "ffmpeg not found (looked for \"" + opt.ffmpegPath + "\"). Install it, add it to the PATH, or locate it "
              "(set OKCAM_FFMPEG); OKCAM_VIDEO_CODEC=raw records uncompressed video."
            : "this ffmpeg has no usable '" + opt.codec + "' encoder (libx264/mjpeg/ffv1); OKCAM_VIDEO_CODEC=raw records uncompressed video.";
        return false;
    }

    void fail(const std::string& why) {
        std::lock_guard<std::mutex> l(m_mx);
        if (m_stats.error.empty()) m_stats.error = why;
        m_armed = false;            // new frames are refused; the queue is discarded by the writer
    }

    void run() {
        if (m_probePending) {                       // the ffmpeg probe was still running when recording was armed
            const std::string enc = m_probe.get();
            std::string reason;
            if (!checkCodec(m_opt, enc, reason)) {
                fail(reason);
            } else {
                std::lock_guard<std::mutex> l(m_mx);
                m_codec = video_detail::resolveCodec(m_opt.codec, enc);
                m_stats.encoder = m_codec == "raw" ? "raw RGB" : (m_codec + " (ffmpeg)");
            }
        }
        std::unique_ptr<IVideoSink> sink;
        int curW = 0, curH = 0, part = -1;
        std::ofstream csv;
        uint64_t frameNo = 0;
        double sofRate = 0;                         // frame starts per second, measured on the first frames (0: unknown)
        double writtenFps = m_opt.fps / std::max(1, m_opt.frameDivider);
        bool measured = false;
        Item prev;                                  // the last frame written (copied in place of dropped ones)
        bool havePrev = false;
        auto closeSink = [&]() {
            if (!sink) return;
            std::string err;
            if (!sink->close(err) && !err.empty()) fail(err);
            sink.reset();
        };
        // one row of the CSV + the frame itself
        auto writeOne = [&](const std::vector<uint8_t>& data, const VideoSync& sync, double hostMs, bool dup, int part_) {
            std::string err;
            if (!sink->write(data.data(), data.size(), err)) { fail(err.empty() ? "video write failed" : err); return false; }
            csv << frameNo << ',' << hostMs << ',';
            if (sync.valid) csv << sync.audioTs << ',' << sync.sofCount << ',' << sync.sofTs << ',' << sync.audioSeq;
            else csv << ",,,";                                // no audio timebase: empty columns
            csv << ',' << part_ << ',' << (dup ? 1 : 0) << '\n';
            frameNo++;
            std::lock_guard<std::mutex> l(m_mx);
            m_stats.framesWritten++;
            if (dup) m_stats.framesHeld++;
            return true;
        };
        for (;;) {
            Item it;
            {
                std::unique_lock<std::mutex> l(m_mx);
                m_cv.wait(l, [this] { return m_stop || !m_queue.empty(); });
                if (m_queue.empty()) break;                       // stopping and nothing left
                it = std::move(m_queue.front());
                m_queue.pop_front();
            }
            const std::size_t bytes = it.data.size();
            bool failed;
            {
                std::lock_guard<std::mutex> l(m_mx);
                failed = !m_stats.error.empty();
            }
            if (!failed) {
                if (!sink || it.w != curW || it.h != curH) {      // first frame, or the frame size changed: a new file
                    closeSink();
                    part++;
                    curW = it.w; curH = it.h;
                    if (!measured) {                              // first file: measure the real frame rate before starting the encoder
                        measured = true;
                        sofRate = measureSofRate(it);
                        if (sofRate > 0) writtenFps = sofRate / std::max(1, m_opt.frameDivider);
                    }
                    VideoEncodeSettings enc{m_opt.ffmpegPath, m_opt.crf, m_opt.x264Preset, m_opt.scalePercent, "", ""};
                    std::string tc;
                    if (m_opt.timecode && it.sync.valid) {
                        tc = startTimecode(it.sync, sofRate, writtenFps);
                        enc.timecode = tc;
                        enc.comment = startComment(it.sync, sofRate, writtenFps);
                    }
                    char suffix[16];
                    std::snprintf(suffix, sizeof suffix, part == 0 ? "" : "_p%02d", part);
                    const std::string base = (std::filesystem::path(m_dir) / (m_session + "_video" + suffix)).string();
                    std::string err;
                    sink = m_opt.sinkFactory(base, curW, curH, writtenFps, m_codec, enc, err);
                    if (!sink) {
                        fail(err.empty() ? "cannot open the video output" : err);
                    } else {
                        {
                            std::lock_guard<std::mutex> l(m_mx);
                            m_stats.parts = part + 1;
                            m_stats.path = sink->path();
                            m_stats.fps = writtenFps;
                            if (part == 0) m_stats.timecode = tc;
                        }
                        writeInfo(base, curW, curH, writtenFps, sofRate, tc);
                        if (!csv.is_open()) {
                            csv.open((std::filesystem::path(m_dir) / (m_session + "_video.csv")).string(), std::ios::trunc);
                            csv << "frame,host_ms,audio_ts,sof_count,sof_ts,audio_seq,part,dup\n";
                        }
                    }
                }
                if (sink) {
                    // frames dropped just before this one (encoder / disk too slow): copies of the previous frame keep the timeline
                    if (havePrev && it.droppedBefore > 0 && m_opt.holdDropped > 0 && prev.w == it.w && prev.h == it.h) {
                        const int n = std::min(it.droppedBefore, m_opt.holdDropped);
                        const double period = sofRate > 0 ? m_opt.tickHz / sofRate : m_opt.tickHz / std::max(1.0, m_opt.fps);
                        for (int i = 1; i <= n && sink; i++) {
                            VideoSync d = prev.sync;
                            const uint64_t step = uint64_t(i) * uint64_t(std::max(1, m_opt.frameDivider));
                            if (d.valid) { d.sofCount += uint32_t(step); d.sofTs += uint64_t(period * double(step)); }
                            if (!writeOne(prev.data, d, prev.hostMs, true, part)) break;
                        }
                    }
                    if (sink) writeOne(it.data, it.sync, it.hostMs, false, part);
                }
            }
            {
                std::lock_guard<std::mutex> l(m_mx);
                m_queuedBytes -= bytes;
                if (m_opt.holdDropped > 0) {                // keep this frame as "previous", recycle the older buffer
                    if (havePrev && m_pool.size() < 8) m_pool.push_back(std::move(prev.data));
                    prev = std::move(it);
                    havePrev = true;
                } else if (m_pool.size() < 8) {
                    m_pool.push_back(std::move(it.data));
                }
            }
        }
        closeSink();
        if (csv.is_open()) csv.close();
    }

    // Frame starts per second from the first frames: the newest queued frame (after up to 400 ms / 8 frames of waiting) against
    // `first`. Both carry (frame-start count, FPGA time of that frame start). 0 if there is no usable pair.
    double measureSofRate(const Item& first) {
        if (!first.sync.valid) return 0;                 // no audio timebase: nothing to measure, do not wait
        std::unique_lock<std::mutex> l(m_mx);
        // 8 frames, or as many as the queue can hold (large frames / small queue)
        const std::size_t capacity = std::max<std::size_t>(2, m_opt.maxQueuedBytes / std::max<std::size_t>(1, first.data.size()));
        const std::size_t want = std::min<std::size_t>(8, capacity - 1);
        m_cv.wait_for(l, std::chrono::milliseconds(400), [&] { return m_stop || m_queue.size() >= want; });
        const VideoSync* last = nullptr;
        for (auto it = m_queue.rbegin(); it != m_queue.rend(); ++it) if (it->sync.valid) { last = &it->sync; break; }
        if (!last || last->sofCount < first.sync.sofCount + 4 || last->sofTs <= first.sync.sofTs) return 0;
        const double rate = m_opt.tickHz * double(last->sofCount - first.sync.sofCount) / double(last->sofTs - first.sync.sofTs);
        return (rate > 0.5 * m_opt.fps && rate < 2.0 * m_opt.fps) ? rate : 0;     // anything else: the nominal rate
    }

    // Time of the first frame on the FPGA clock: its frame start is `latencyFrames` before the latest one the PC knew of.
    double firstFrameSeconds(const VideoSync& s, double sofRate) const {
        const double period = sofRate > 0 ? m_opt.tickHz / sofRate : m_opt.tickHz / std::max(1.0, m_opt.fps);
        return (double(s.sofTs) - double(m_opt.latencyFrames) * period) / m_opt.tickHz;
    }
    std::string startTimecode(const VideoSync& s, double sofRate, double fps) const {
        double sec = std::fmod(firstFrameSeconds(s, sofRate), 86400.0);     // timecode wraps at 24 h
        if (sec < 0) sec += 86400.0;
        const int base = std::max(1, int(std::lround(fps)));
        long long whole = (long long)sec;
        int ff = std::min(base - 1, int((sec - double(whole)) * base));
        char b[32];
        std::snprintf(b, sizeof b, "%02lld:%02lld:%02lld:%02d", whole / 3600, (whole / 60) % 60, whole % 60, ff);
        return b;
    }
    std::string startComment(const VideoSync& s, double sofRate, double fps) const {
        const double period = sofRate > 0 ? m_opt.tickHz / sofRate : m_opt.tickHz / std::max(1.0, m_opt.fps);
        const long long firstTicks = (long long)(double(s.sofTs) - double(m_opt.latencyFrames) * period);
        char b[400];
        std::snprintf(b, sizeof b, "okCameraApp CEA-DARWIN; timecode=FPGA clock origin (same as the BWF TimeReference of the WAV files); "
                      "fpga_tick_hz=%.0f; first_frame_sof=%lld; first_frame_ticks=%lld; latency_frames=%d; fps_written=%.6f",
                      m_opt.tickHz, (long long)s.sofCount - m_opt.latencyFrames, firstTicks, m_opt.latencyFrames, fps);
        return b;
    }

    void writeInfo(const std::string& base, int w, int h, double fps, double sofRate, const std::string& tc) {
        std::ofstream f(base + "_info.txt", std::ios::trunc);
        f << "okCameraApp video recording\n"
          << "file: " << m_stats.path << "\n"
          << "size: " << w << "x" << h << "\n"
          << "pixel_format: rgb24 (8-bit R,G,B per pixel) as read from the camera pipeline\n"
          << "encoder: " << m_stats.encoder << "\n"
          << "quality: crf " << m_opt.crf << ", x264 preset " << m_opt.x264Preset << " (h264); picture scaled to " << m_opt.scalePercent
          << "% (the size above is the CAMERA's, the file is smaller); 1 frame out of " << m_opt.frameDivider << " recorded\n"
          << "nominal_fps: " << m_opt.fps / std::max(1, m_opt.frameDivider) << "\n"
          << "fps_written: " << fps << (sofRate > 0 ? " (measured from the frame starts of the FPGA)" : " (nominal: no audio timebase)")
          << " (per-frame timing: <session>_video.csv)\n"
          << "timecode: " << (tc.empty() ? "none" : tc) << " (first frame, FPGA clock origin, same as the BWF TimeReference of the WAV files)\n"
          << "latency_frames: " << m_opt.latencyFrames << " (frame starts between the start of the first frame and the PC reading it)\n"
          << "dup column of the CSV: 1 = copy of the previous frame written in place of a frame dropped by the recorder\n"
          << "fpga_tick_hz: 99960000 (audio_ts / sof_ts columns of the CSV, and the ts columns of the audio CSVs)\n"
          << "sof_count: number of video frame starts the gateware had counted when the PC read the frame; the offset between\n"
          << "  a frame and its frame start is a constant pipeline latency (a few frames): calibrate it once with an event that\n"
          << "  is both visible and audible.\n";
    }

    mutable std::mutex m_mx;
    std::condition_variable m_cv;
    std::deque<Item> m_queue;
    std::vector<std::vector<uint8_t>> m_pool;       // recycled frame buffers (no allocation per frame)
    std::size_t m_queuedBytes = 0;
    VideoRecorderOptions m_opt;
    int m_droppedSinceLast = 0;                 // frames dropped since the last one queued
    uint64_t m_framesOffered = 0;               // frames given to writeFrame since start (frameDivider)
    std::string m_dir, m_session, m_codec;
    std::shared_future<std::string> m_probe;   // ffmpeg encoder list still being probed (m_probePending)
    bool m_probePending = false;
    VideoStats m_stats;
    Clock::time_point m_startTime;
    bool m_armed = false, m_stop = false;
    std::thread m_thread;
};

}  // namespace okcli
