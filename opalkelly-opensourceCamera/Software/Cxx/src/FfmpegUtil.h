/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// FfmpegUtil.h — locating and probing the external `ffmpeg` program, and the process pipes used to feed it (video recorder, FLAC
// audio recorder). Header-only, no dependency on the FrontPanel API.

#pragma once

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace okcli {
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

inline std::string ffmpegPathOrDefault(const std::string& given) {
    if (!given.empty()) return given;
    const char* env = std::getenv("OKCAM_FFMPEG");
    return (env && *env) ? env : findFfmpeg();
}

}  // namespace video_detail
}  // namespace okcli
